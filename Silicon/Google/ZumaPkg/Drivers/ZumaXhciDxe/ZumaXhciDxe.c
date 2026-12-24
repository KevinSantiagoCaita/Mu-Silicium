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

// Exynos USI HSI2C v2.2 offsets (from SamsungPkg HsI2c.h)
#define HSI2C_CTRL             0x00U
#define HSI2C_FIFO_CTRL        0x04U
#define HSI2C_INT_STATUS       0x24U
#define HSI2C_FIFO_STATUS      0x30U
#define HSI2C_TX_DATA          0x34U
#define HSI2C_RX_DATA          0x38U
#define HSI2C_CONF             0x40U
#define HSI2C_AUTO_CONF        0x44U
#define HSI2C_TRANS_STATUS     0x50U
#define HSI2C_ADDRESS          0x70U

#define HSI2C_RXFIFO_EMPTY     (1U << 24)
#define HSI2C_INT_TRANS_DONE   (1U << 7)
#define HSI2C_INT_NO_DEV       (1U << 10)
#define HSI2C_AUTO_MODE        (1U << 31)
#define HSI2C_READ_WRITE       (1U << 16)
#define HSI2C_STOP_AFTER_TRANS (1U << 17)
#define HSI2C_MASTER_RUN       (1U << 31)
#define HSI2C_RXCHON           (1U << 6)
#define HSI2C_TXCHON           (1U << 7)
#define HSI2C_MASTER           (1U << 3)
#define HSI2C_FUNC_MODE_I2C    (1U << 0)

#define MAX77759_ADDR          0x25U
#define MAX77759_CHRG_ADDR     0x69U
#define EUSB_REPEATER_ADDR     0x3EU
#define CHG_CNFG_00            0xB9U
#define CHG_CNFG_18            0xCBU
#define TCPC_VENDOR_ID         0x00U
#define TCPC_CONTROL           0x19U
#define TCPC_ROLE_CONTROL      0x1AU
#define TCPC_POWER_CONTROL     0x1CU
#define TCPC_CC_STATUS         0x1DU
#define TCPC_POWER_STATUS      0x1EU
#define TCPC_COMMAND           0x23U
#define TCPC_CMD_DIS_SINK_VBUS 0x55U
#define TCPC_CMD_SRC_VBUS_DEF  0x77U
#define TCPC_CMD_LOOK4CONN     0x99U

STATIC
BOOLEAN
TcpcWaitDone (
  IN UINTN  Base
  )
{
  UINT32  T;
  UINT32  St;

  for (T = 0; T < 100000; T++) {
    St = MmioRead32 (Base + HSI2C_INT_STATUS);
    if ((St & HSI2C_INT_NO_DEV) != 0) {
      MmioWrite32 (Base + HSI2C_INT_STATUS, St);
      return FALSE;
    }
    if ((St & HSI2C_INT_TRANS_DONE) != 0) {
      MmioWrite32 (Base + HSI2C_INT_STATUS, St);
      return TRUE;
    }
    __asm__ volatile ("yield");
  }
  return FALSE;
}

STATIC
BOOLEAN
I2cWriteReg (
  IN UINTN  Base,
  IN UINT8  Addr,
  IN UINT8  Reg,
  IN UINT8  Val
  )
{
  MmioWrite32 (Base + HSI2C_INT_STATUS, 0xFFFFFFFFU);
  MmioWrite32 (Base + HSI2C_ADDRESS, ((UINT32)Addr << 10));
  MmioWrite32 (Base + HSI2C_CONF, MmioRead32 (Base + HSI2C_CONF) | HSI2C_AUTO_MODE);
  MmioWrite32 (Base + HSI2C_CTRL, HSI2C_TXCHON | HSI2C_MASTER | HSI2C_FUNC_MODE_I2C);
  MmioWrite32 (Base + HSI2C_AUTO_CONF, HSI2C_STOP_AFTER_TRANS | 2U);
  MmioWrite32 (Base + HSI2C_TX_DATA, Reg);
  MmioWrite32 (Base + HSI2C_TX_DATA, Val);
  MmioWrite32 (Base + HSI2C_AUTO_CONF, HSI2C_MASTER_RUN | HSI2C_STOP_AFTER_TRANS | 2U);
  return TcpcWaitDone (Base);
}

STATIC
INT32
I2cReadReg (
  IN UINTN  Base,
  IN UINT8  Addr,
  IN UINT8  Reg
  )
{
  UINT32  T;

  MmioWrite32 (Base + HSI2C_INT_STATUS, 0xFFFFFFFFU);
  MmioWrite32 (Base + HSI2C_ADDRESS, ((UINT32)Addr << 10));
  MmioWrite32 (Base + HSI2C_CONF, MmioRead32 (Base + HSI2C_CONF) | HSI2C_AUTO_MODE);

  // Write register offset (no STOP -> repeated start)
  MmioWrite32 (Base + HSI2C_CTRL, HSI2C_TXCHON | HSI2C_MASTER | HSI2C_FUNC_MODE_I2C);
  MmioWrite32 (Base + HSI2C_AUTO_CONF, 1U);
  MmioWrite32 (Base + HSI2C_TX_DATA, Reg);
  MmioWrite32 (Base + HSI2C_AUTO_CONF, HSI2C_MASTER_RUN | 1U);
  if (!TcpcWaitDone (Base)) {
    return -1;
  }

  // Read 1 byte with STOP
  MmioWrite32 (Base + HSI2C_INT_STATUS, 0xFFFFFFFFU);
  MmioWrite32 (Base + HSI2C_CTRL, HSI2C_RXCHON | HSI2C_MASTER | HSI2C_FUNC_MODE_I2C);
  MmioWrite32 (Base + HSI2C_AUTO_CONF, HSI2C_MASTER_RUN | HSI2C_STOP_AFTER_TRANS | HSI2C_READ_WRITE | 1U);
  if (!TcpcWaitDone (Base)) {
    return -2;
  }

  for (T = 0; T < 50000; T++) {
    if ((MmioRead32 (Base + HSI2C_FIFO_STATUS) & HSI2C_RXFIFO_EMPTY) == 0) {
      return (INT32)(MmioRead32 (Base + HSI2C_RX_DATA) & 0xFFU);
    }
    __asm__ volatile ("yield");
  }
  return -3;
}

#define TcpcWriteReg(Base, Reg, Val) I2cWriteReg ((Base), MAX77759_ADDR, (Reg), (Val))
#define TcpcReadReg(Base, Reg)       I2cReadReg  ((Base), MAX77759_ADDR, (Reg))

STATIC
VOID
ZumaTcpcProbeAndSetDfp (
  VOID
  )
{
  UINTN  Base = ZUMA_HSI2C_TCPC_BASE;
  INT32  Vid;
  INT32  Role;
  INT32  Cc;
  INT32  Pwr;

  Vid  = TcpcReadReg (Base, TCPC_VENDOR_ID);
  Role = TcpcReadReg (Base, TCPC_ROLE_CONTROL);
  Cc   = TcpcReadReg (Base, TCPC_CC_STATUS);
  Pwr  = TcpcReadReg (Base, TCPC_POWER_STATUS);

  ZumaLogMark (0x80, (UINT32)Vid);
  ZumaLogMark (0x81, (UINT32)Role);
  ZumaLogMark (0x82, (UINT32)Cc);
  ZumaLogMark (0x83, (UINT32)Pwr);

  // Only flip ROLE_CONTROL / VBUS if MAX77759 vendor ID responds (0x6A).
  if (Vid == 0x6A) {
    UINT32   Delay;
    BOOLEAN  Ok;

    // 1. Disable sink VBUS path
    TcpcWriteReg (Base, TCPC_COMMAND, TCPC_CMD_DIS_SINK_VBUS);
    for (Delay = 0; Delay < 500000; Delay++) {
      __asm__ volatile ("yield");
    }

    // 2. CC1=Rp (01), CC2=Rp (01), Rp=Default (00), DRP=0 => 0x05 (DFP host)
    Ok = TcpcWriteReg (Base, TCPC_ROLE_CONTROL, 0x05U);
    ZumaLogMark (0x84, Ok ? (UINT32)TcpcReadReg (Base, TCPC_ROLE_CONTROL) : 0xDEAD0001U);

    // 2b. Check TCPC_CONTROL (0x19) / POWER_CONTROL (0x1C) and issue Look4Connection (0x99)
    ZumaLogMark (0xA0, (UINT32)TcpcReadReg (Base, TCPC_CONTROL));
    ZumaLogMark (0xA1, (UINT32)TcpcReadReg (Base, TCPC_POWER_CONTROL));
    TcpcWriteReg (Base, TCPC_COMMAND, TCPC_CMD_LOOK4CONN);
    for (Delay = 0; Delay < 500000; Delay++) {
      __asm__ volatile ("yield");
    }
    ZumaLogMark (0xA2, (UINT32)TcpcReadReg (Base, TCPC_CC_STATUS));

    // 3. Source VBUS Default Voltage (5V)
    TcpcWriteReg (Base, TCPC_COMMAND, TCPC_CMD_SRC_VBUS_DEF);
    for (Delay = 0; Delay < 2000000; Delay++) {
      __asm__ volatile ("yield");
    }

    ZumaLogMark (0x85, (UINT32)TcpcReadReg (Base, TCPC_POWER_STATUS));
    ZumaLogMark (0x86, (UINT32)TcpcReadReg (Base, TCPC_CC_STATUS));

    // 4. Enable MAX77759 Charger (0x69) OTG 5V boost (from gs101_standby_to_otg)
    {
      INT32  B9 = I2cReadReg (Base, MAX77759_CHRG_ADDR, CHG_CNFG_00);
      INT32  Cb = I2cReadReg (Base, MAX77759_CHRG_ADDR, CHG_CNFG_18);
      ZumaLogMark (0x87, (UINT32)B9);
      ZumaLogMark (0x88, (UINT32)Cb);
      if ((B9 >= 0) && (Cb >= 0)) {
        I2cWriteReg (Base, MAX77759_CHRG_ADDR, CHG_CNFG_18, (UINT8)((Cb & 0xFF) | 0x08U));
        I2cWriteReg (Base, MAX77759_CHRG_ADDR, CHG_CNFG_00, (UINT8)(((B9 & 0xF0) | 0x0AU) & 0xFFU));
        for (Delay = 0; Delay < 2000000; Delay++) {
          __asm__ volatile ("yield");
        }
        ZumaLogMark (0x89, (UINT32)I2cReadReg (Base, MAX77759_CHRG_ADDR, CHG_CNFG_00));
        ZumaLogMark (0x8A, (UINT32)TcpcReadReg (Base, TCPC_POWER_STATUS));
      }
    }

    // 4b. Stage 2aj: MAX77759 reg 0x93 = D+/D- data path switches!
    // (Disassembled from tcpci_max77759.ko enable_data_path_locked: 0x09 = ON, 0x00 = OFF)
    {
      INT32  SwBefore = TcpcReadReg (Base, 0x93U);
      ZumaLogMark (0xB0, (UINT32)SwBefore);
      TcpcWriteReg (Base, 0x93U, 0x09U);
      for (Delay = 0; Delay < 500000; Delay++) {
        __asm__ volatile ("yield");
      }
      ZumaLogMark (0xB1, (UINT32)TcpcReadReg (Base, 0x93U));
    }

    // 5. eusb-repeater @ 0x3E: reg 0xB2 bit 6 (0x40) is Disabled mode!
    // (Disassembled from eusb_repeater.ko eusb_repeater_ctrl @ 0x400)
    {
      INT32  Rb2 = I2cReadReg (Base, EUSB_REPEATER_ADDR, 0xB2U);
      ZumaLogMark (0x8B, (UINT32)Rb2);
      if (Rb2 >= 0) {
        I2cWriteReg (Base, EUSB_REPEATER_ADDR, 0xB2U, (UINT8)((Rb2 & ~0x40U) & 0xFFU));
        for (Delay = 0; Delay < 500000; Delay++) {
          __asm__ volatile ("yield");
        }
        ZumaLogMark (0x8C, (UINT32)I2cReadReg (Base, EUSB_REPEATER_ADDR, 0xB2U));
      }
      // Stage 2aq: revert mistaken 0x50 (uart_port1) write; dump real eusb_repeater regs
      ZumaLogMark (0x8D, (UINT32)I2cReadReg (Base, EUSB_REPEATER_ADDR, 0x50U));
      ZumaLogMark (0xB5, (UINT32)I2cReadReg (Base, EUSB_REPEATER_ADDR, 0x60U));
      ZumaLogMark (0xB6, (UINT32)I2cReadReg (Base, EUSB_REPEATER_ADDR, 0x70U));
      ZumaLogMark (0xB7, (UINT32)I2cReadReg (Base, EUSB_REPEATER_ADDR, 0x71U));
      ZumaLogMark (0xB8, (UINT32)I2cReadReg (Base, EUSB_REPEATER_ADDR, 0x72U));
      ZumaLogMark (0xB9, (UINT32)I2cReadReg (Base, EUSB_REPEATER_ADDR, 0x73U));
      ZumaLogMark (0xBA, (UINT32)I2cReadReg (Base, EUSB_REPEATER_ADDR, 0x77U));
      ZumaLogMark (0xBB, (UINT32)I2cReadReg (Base, EUSB_REPEATER_ADDR, 0x78U));
      ZumaLogMark (0xBC, (UINT32)I2cReadReg (Base, EUSB_REPEATER_ADDR, 0x79U));
      ZumaLogMark (0xBD, (UINT32)I2cReadReg (Base, EUSB_REPEATER_ADDR, 0xB0U));
      ZumaLogMark (0xBE, (UINT32)I2cReadReg (Base, EUSB_REPEATER_ADDR, 0xB6U));
      ZumaLogMark (0xBF, (UINT32)I2cReadReg (Base, EUSB_REPEATER_ADDR, 0xB7U));
    }
  }
}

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

  // Probe MAX77759 TCPC over HSI2C (0x10CB0000, addr 0x25) and assert DFP/Rp + OTG 5V
  ZumaTcpcProbeAndSetDfp ();

  // Stage 2ab: Run exynos_usbcon_init_link (from phy-exynos-usbdrd-eusb-super.ko)
  // before switching DWC3 PRTCAPDIR -> Host mode.
  {
    UINTN   Phy = ZUMA_USB_PHY_BASE;
    UINT32  V;
    UINT32  D;

    ZumaLogMark (0x90, MmioRead32 (Phy + 0x04));
    V = MmioRead32 (Phy + 0x04);
    MmioWrite32 (Phy + 0x04, (V & ~0x1F00U) | 0x1E00U);
    for (D = 0; D < 100000; D++) {
      __asm__ volatile ("yield");
    }
    MmioWrite32 (Phy + 0x04, V | 0x1FF0U);

    V = MmioRead32 (Phy + 0x0C);
    MmioWrite32 (Phy + 0x0C, V | 1U);
    for (D = 0; D < 10000; D++) {
      __asm__ volatile ("yield");
    }
    MmioWrite32 (Phy + 0x0C, V & ~1U);

    // Stage 2aj: Disable Device-mode D+ pullup (exynos_usbcon_dp_pullup_en(0) @ 0x48d0)
    // Clearing bits [1:0] of PHY + 0x10 instead of forcing 0x03 (Device pullup ON).
    V = MmioRead32 (Phy + 0x10);
    ZumaLogMark (0xB2, V);
    MmioWrite32 (Phy + 0x10, V & ~3U);
    ZumaLogMark (0xB3, MmioRead32 (Phy + 0x10));

    // Tail of exynos_usbcon_init_link (phy-exynos-usbdrd-eusb-super.ko 0x4720..0x479c)
    ZumaLogMark (0x93, MmioRead32 (Phy + 0x50));
    ZumaLogMark (0x94, MmioRead32 (Phy + 0x54));
    ZumaLogMark (0x95, MmioRead32 (Phy + 0x58));
    ZumaLogMark (0x96, MmioRead32 (Phy + 0x6C));

    MmioWrite32 (Phy + 0x50, MmioRead32 (Phy + 0x50) & ~1U);
    MmioWrite32 (Phy + 0x58, (MmioRead32 (Phy + 0x58) & ~0x10000000U) | 0x01000000U);
    MmioWrite32 (Phy + 0x5C, 0x0000FF00U);
    MmioWrite32 (Phy + 0x60, 0x00000001U);
    MmioWrite32 (Phy + 0x54, MmioRead32 (Phy + 0x54) | 0x00001111U);
    MmioWrite32 (Phy + 0x6C, MmioRead32 (Phy + 0x6C) | 0x00070007U);

    ZumaLogMark (0x91, MmioRead32 (Phy + 0x04));
    ZumaLogMark (0x92, MmioRead32 (Phy + 0x10));

    // Stage 2af: Full phy_exynos_eusb_initiate (0x41a0..0x4350) @ 0x11110000
    {
      UINTN   Eusb = Phy + 0x10000U;
      UINT32  Ev;
      ZumaLogMark (0x97, MmioRead32 (Eusb + 0x00));
      ZumaLogMark (0x98, MmioRead32 (Eusb + 0x04));
      ZumaLogMark (0x99, MmioRead32 (Eusb + 0x08));

      // 1. Hold reset/power
      MmioWrite32 (Eusb + 0x00, MmioRead32 (Eusb + 0x00) | 0x33U);
      // 2. refclk 19.2 MHz (0x4224..0x4230)
      Ev = MmioRead32 (Eusb + 0x04) | 0x400U;
      MmioWrite32 (Eusb + 0x04, (Ev & ~0x70U) | 0x20U);
      // 3. PLL mult 0x120 @ bits [19:8] (0x4234..0x424c)
      Ev = MmioRead32 (Eusb + 0x08);
      MmioWrite32 (Eusb + 0x08, (Ev & ~0x000FFF00U) | (0x120U << 8));
      // 4. eusb + 0x0C bits [11:8] = 0x1 (0x4250..0x4268)
      Ev = MmioRead32 (Eusb + 0x0C);
      MmioWrite32 (Eusb + 0x0C, (Ev & ~0x00000F00U) | 0x100U);
      // 5. Clear [6:0] of +0x08, [2:1] of +0x14, bit 6 of +0x20 (0x4280..0x42cc)
      MmioWrite32 (Eusb + 0x08, MmioRead32 (Eusb + 0x08) & ~0x7FU);
      MmioWrite32 (Eusb + 0x14, MmioRead32 (Eusb + 0x14) & ~0x06U);
      MmioWrite32 (Eusb + 0x20, MmioRead32 (Eusb + 0x20) & ~0x40U);

      // 6. Reset release sequence (0x42d0..0x4350)
      MmioWrite32 (Eusb + 0x04, MmioRead32 (Eusb + 0x04) & ~1U);
      for (D = 0; D < 50000; D++) {
        __asm__ volatile ("yield");
      }
      MmioWrite32 (Eusb + 0x00, MmioRead32 (Eusb + 0x00) & ~1U);
      for (D = 0; D < 50000; D++) {
        __asm__ volatile ("yield");
      }
      MmioWrite32 (Eusb + 0x04, MmioRead32 (Eusb + 0x04) | 1U);
      for (D = 0; D < 300000; D++) {
        __asm__ volatile ("yield");
      }
      MmioWrite32 (Eusb + 0x00, MmioRead32 (Eusb + 0x00) & ~0x30U);

      ZumaLogMark (0x9D, MmioRead32 (Eusb + 0x00));
      ZumaLogMark (0x9E, MmioRead32 (Eusb + 0x04));
      ZumaLogMark (0x9F, MmioRead32 (Eusb + 0x08));
      // Live eUSB2 state machine (phy_exynos_eusb_get_eusb_state: 0x1110015C & 0x1F)
      ZumaLogMark (0xB4, MmioRead32 (Phy + 0x15CU));
    }
  }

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

  // Apply exact dwc3_exynos_core_init register config from dwc3-exynos-usb.ko
  // (base 0x1121C100; avoids crashing CORESOFTRESET/PHYSOFTRESET).
  {
    UINTN   Core = ZUMA_USB_DWC3_BASE + 0xC100U;
    UINT32  V;

    V = MmioRead32 (Core + 0x00); // GSBUSCFG0
    MmioWrite32 (Core + 0x00, 0x2222000FU);

    V = MmioRead32 (Core + 0x04); // GSBUSCFG1
    MmioWrite32 (Core + 0x04, 0x00002F00U);

    V = MmioRead32 (Core + 0x2C); // GUCTL
    ZumaLogMark (0xA3, V);
    MmioWrite32 (Core + 0x2C, 0x0D0368C8U); // exact live Android GUCTL (incl REFCLKPER=0x34)
    ZumaLogMark (0xA4, MmioRead32 (Core + 0x2C));

    MmioWrite32 (Core + 0x30, 0x81201988U); // exact live Android GUCTL1

    V = MmioRead32 (Core + 0x100); // GUSB2PHYCFG0
    MmioWrite32 (Core + 0x100, 0x00102400U); // Stage 2an: exact live Android Host value (ENBLSLPM=0, SUSPHY=0)

    V = MmioRead32 (Core + 0x1C0); // GUSB3PIPECTL0
    MmioWrite32 (Core + 0x1C0, 0x01021002U); // exact live Android GUSB3PIPECTL0 (bit 28 = 0)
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
             (UINTN)0x8000
             );

  ZumaLogMark (0x62, (UINT32)Status);
  return Status;
}
