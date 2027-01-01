/** @file
  Zuma (Pixel 8 / shiba) UFS PHY/UniPro calibration wrapper using the verbatim
  Google Tensor G3 tables from drivers/ufs/zuma/ufs-cal.h
  (android-gs-shusky-5.15-android15).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/TimerLib.h>
#include <Library/UfsCalAdapterLib.h>
#include <Library/UfsHostBridge.h>

#include <Zuma.h>

typedef UINT8   u8;
typedef UINT16  u16;
typedef UINT32  u32;
typedef UINT64  u64;

/* Avoid struct/enum name clash with SamsungPkg's UfsCalAdapterLib.h */
#define uic_pwr_mode      zuma_uic_pwr_mode
#define ufs_cal_param     zuma_ufs_cal_param
#define ufs_cal_errno     zuma_ufs_cal_errno
#define HOST_EMBD         zuma_HOST_EMBD
#define HOST_CARD         zuma_HOST_CARD
#define GEAR_1            zuma_GEAR_1
#define GEAR_2            zuma_GEAR_2
#define GEAR_3            zuma_GEAR_3
#define GEAR_4            zuma_GEAR_4
#define UFS_CAL_NO_ERROR  zuma_UFS_CAL_NO_ERROR
#define UFS_CAL_TIMEOUT   zuma_UFS_CAL_TIMEOUT
#define UFS_CAL_ERROR     zuma_UFS_CAL_ERROR
#define UFS_CAL_INV_ARG   zuma_UFS_CAL_INV_ARG
#include "zuma/ufs-cal.h"
#undef HOST_EMBD
#undef HOST_CARD
#undef GEAR_1
#undef GEAR_2
#undef GEAR_3
#undef GEAR_4
#undef UFS_CAL_NO_ERROR
#undef UFS_CAL_TIMEOUT
#undef UFS_CAL_ERROR
#undef UFS_CAL_INV_ARG

#define ZUMA_TX_LANE_0                 0U
#define ZUMA_RX_LANE_0                 4U
#define ZUMA_TX_LINE_RESET_US          3200U
#define ZUMA_RX_LINE_RESET_US          1000U
#define ZUMA_PHY_PMA_LANE_OFFSET       0x800U
#define ZUMA_UNIP_COMP_AXI_AUX_FIELD   0x040U
#define ZUMA_UNIP_DL_ERROR_IRQ_MASK    0x4844U
#define ZUMA_PA_ERROR_IND_RECEIVED     (1U << 15)
#define ZUMA_WSTRB                     (0xFU << 24)
#define ZUMA_DELAY_US                  40U
#define ZUMA_TIMEOUT_ITERS             1000U

#define ZUMA_FAST_MODE                 1U
#define ZUMA_SLOW_MODE                 2U
#define ZUMA_FASTAUTO_MODE             4U
#define ZUMA_SLOWAUTO_MODE             5U
#define ZUMA_PA_HS_MODE_A              1U
#define ZUMA_PA_HS_MODE_B              2U

STATIC
UINT32
ZumaMclkPeriod (
  UINT32  MclkRate
  )
{
  return 1000000000U / MclkRate;
}

STATIC
UINT32
ZumaMclkPeriodRndOff (
  UINT32  MclkRate
  )
{
  return (1000000000U / MclkRate) + (((1000000000U % MclkRate) > (MclkRate >> 1)) ? 1U : 0U);
}

STATIC
UINT32
ZumaMclkPeriodUnipro18 (
  UINT32  MclkRate
  )
{
  return (UINT32)(16000000000ULL / MclkRate);
}

STATIC
UINT32
ZumaLineResetTicks (
  UINT32  MclkRate,
  UINT32  TimeUs
  )
{
  return (UINT32)(((UINT64)MclkRate * (UINT64)TimeUs) / 1000000ULL);
}

STATIC
VOID
ZumaSetPcs (
  struct UfsHost  *Ufs,
  UINT32           Lane,
  UINT32           Offset,
  UINT32           Value
  )
{
  UINTN  UniPro = (UINTN)Ufs->UniProAddr;

  MmioWrite32 (UniPro + ZUMA_UNIP_COMP_AXI_AUX_FIELD, ZUMA_WSTRB | (Lane & 0xFFFFU));
  MmioWrite32 (UniPro + Offset, Value);
  MmioWrite32 (UniPro + ZUMA_UNIP_COMP_AXI_AUX_FIELD, ZUMA_WSTRB);
}

STATIC
BOOLEAN
ZumaPollPma (
  struct UfsHost  *Ufs,
  UINT32           Addr,
  UINT32           Mask,
  UINT32           Iters
  )
{
  UINT32  i;

  for (i = 0; i < Iters; i++) {
    if ((MmioRead32 ((UINTN)Ufs->PhyPma + Addr) & Mask) == Mask) {
      return TRUE;
    }
    MicroSecondDelay (ZUMA_DELAY_US);
  }
  return FALSE;
}

STATIC
BOOLEAN
ZumaWaitCdr (
  struct UfsHost  *Ufs,
  UINT32           Addr,
  UINT32           Mask,
  UINT32           Lane
  )
{
  UINT32  i;
  UINT32  Off = Addr + ZUMA_PHY_PMA_LANE_OFFSET * Lane;

  for (i = 0; i < 100U; i++) {
    MicroSecondDelay (ZUMA_DELAY_US);
    if ((MmioRead32 ((UINTN)Ufs->PhyPma + Off) & Mask) == Mask) {
      return TRUE;
    }
    MicroSecondDelay (ZUMA_DELAY_US);
    MmioWrite32 ((UINTN)Ufs->PhyPma + 0x888U + ZUMA_PHY_PMA_LANE_OFFSET * Lane, 0x10U);
    MmioWrite32 ((UINTN)Ufs->PhyPma + 0x888U + ZUMA_PHY_PMA_LANE_OFFSET * Lane, 0x18U);
  }
  return FALSE;
}

STATIC
BOOLEAN
ZumaMatchMode (
  struct UicPwrMode  *Pmd,
  UINT32              Mode
  )
{
  UINT8  M;
  UINT8  G;

  if (Mode == PMD_ALL) {
    return TRUE;
  }
  if (Pmd == NULL) {
    return TRUE;
  }
  M = Pmd->Mode;
  G = Pmd->Gear;
  if (((M == ZUMA_FAST_MODE) || (M == ZUMA_FASTAUTO_MODE)) &&
      (Mode >= PMD_HS_G1) && (Mode <= PMD_HS)) {
    return (Mode == PMD_HS) || (G == (Mode - PMD_HS_G1 + 1));
  }
  if (((M == ZUMA_SLOW_MODE) || (M == ZUMA_SLOWAUTO_MODE)) &&
      (Mode >= PMD_PWM_G1) && (Mode <= PMD_PWM)) {
    return (Mode == PMD_PWM) || (G == (Mode - PMD_PWM_G1 + 1));
  }
  return FALSE;
}

STATIC
UfsCalError
ZumaApplyTable (
  struct UfsCalParam      *Param,
  struct ufs_cal_phy_cfg  *Cfg,
  struct UicPwrMode       *Pmd
  )
{
  struct UfsHost  *Ufs    = (struct UfsHost *)Param->Host;
  UINTN            UniPro = (UINTN)Ufs->UniProAddr;
  UINTN            Pma    = (UINTN)Ufs->PhyPma;
  UINTN            Hci    = (UINTN)Ufs->IoAddr;
  UINT32           Mclk   = (Param->MclkRate != 0) ? Param->MclkRate : 38400000U;
  UINT32           Lanes  = (Param->AvailableLane != 0) ? Param->AvailableLane : 2U;
  UINT32           ActRx  = (Param->ActiveRxLane != 0) ? Param->ActiveRxLane : Lanes;
  UINT32           ConnRx = (Param->ConnectedRxLane != 0) ? Param->ConnectedRxLane : Lanes;
  UINT32           i;

  if (Cfg == NULL) {
    return UFS_CAL_INV_ARG;
  }

  for (; Cfg->lyr != PHY_CFG_NONE; Cfg++) {
    for (i = 0; i < Lanes; i++) {
      if ((Pmd != NULL) && !ZumaMatchMode (Pmd, Cfg->flg)) {
        continue;
      }

      if (i > 0) {
        switch (Cfg->lyr) {
        case HCI_AH8_THIBERN:
        case HCI_AH8_REFCLKGATINGTING:
        case HCI_AH8_ACTIVE_LANE:
        case HCI_AH8_CMN:
        case HCI_AH8_TRSV:
        case HCI_STD:
        case PHY_PCS_COMN:
        case UNIPRO_STD_MIB:
        case UNIPRO_DBG_MIB:
        case UNIPRO_ADAPT_LENGTH:
        case UNIPRO_DBG_PRD:
        case PHY_PMA_COMN:
        case UNIPRO_DBG_APB:
        case PHY_PLL_WAIT:
        case COMMON_WAIT:
          continue;
        default:
          break;
        }
      } else {
        switch (Cfg->lyr) {
        case HCI_AH8_THIBERN:
        case HCI_AH8_REFCLKGATINGTING:
        case HCI_AH8_ACTIVE_LANE:
        case HCI_AH8_CMN:
        case HCI_AH8_TRSV:
          /* AH8 disabled during UEFI bring-up */
          continue;
        default:
          break;
        }
      }

      if ((i >= ActRx) &&
          ((Cfg->lyr == PHY_CDR_WAIT) || (Cfg->lyr == PHY_EMB_CDR_WAIT) || (Cfg->lyr == PHY_CDR_AFC_WAIT))) {
        continue;
      }
      if ((Cfg->lyr == PHY_PMA_TRSV_LANE1_SQ_OFF) && (i < ConnRx)) {
        continue;
      }
      if ((Cfg->lyr == PHY_PMA_TRSV_SQ) && (i >= ConnRx)) {
        continue;
      }

      switch (Cfg->lyr) {
      case HCI_STD:
        MmioWrite32 (Hci + Cfg->addr, Cfg->val);
        break;
      case UNIPRO_STD_MIB:
      case UNIPRO_DBG_MIB:
      case UNIPRO_DBG_APB:
        MmioWrite32 (UniPro + Cfg->addr, Cfg->val);
        break;
      case UNIPRO_ADAPT_LENGTH: {
        UINT32  Val = MmioRead32 (UniPro + Cfg->addr);
        if ((Val & 0x80U) != 0U) {
          if ((Val & 0x7FU) < 2U) {
            MmioWrite32 (UniPro + Cfg->addr, 0x82U);
          }
        } else {
          while (((Val + 1U) % 4U) != 0U) {
            Val++;
          }
          MmioWrite32 (UniPro + Cfg->addr, Val);
        }
        break;
      }
      case UNIPRO_DBG_PRD:
        MmioWrite32 (UniPro + Cfg->addr, ZumaMclkPeriodUnipro18 (Mclk));
        break;
      case PHY_PCS_COMN:
        MmioWrite32 (UniPro + Cfg->addr, Cfg->val);
        break;
      case PHY_PCS_RX:
        ZumaSetPcs (Ufs, ZUMA_RX_LANE_0 + i, Cfg->addr, Cfg->val);
        break;
      case PHY_PCS_TX:
        ZumaSetPcs (Ufs, ZUMA_TX_LANE_0 + i, Cfg->addr, Cfg->val);
        break;
      case PHY_PCS_RX_PRD:
        ZumaSetPcs (Ufs, ZUMA_RX_LANE_0 + i, Cfg->addr, ZumaMclkPeriod (Mclk));
        break;
      case PHY_PCS_TX_PRD:
        ZumaSetPcs (Ufs, ZUMA_TX_LANE_0 + i, Cfg->addr, ZumaMclkPeriod (Mclk));
        break;
      case PHY_PCS_RX_PRD_ROUND_OFF:
        ZumaSetPcs (Ufs, ZUMA_RX_LANE_0 + i, Cfg->addr, ZumaMclkPeriodRndOff (Mclk));
        break;
      case PHY_PCS_TX_PRD_ROUND_OFF:
        ZumaSetPcs (Ufs, ZUMA_TX_LANE_0 + i, Cfg->addr, ZumaMclkPeriodRndOff (Mclk));
        break;
      case PHY_PCS_RX_LR_PRD: {
        UINT32  Ticks = ZumaLineResetTicks (Mclk, ZUMA_RX_LINE_RESET_US);
        ZumaSetPcs (Ufs, ZUMA_RX_LANE_0 + i, Cfg->addr, (Ticks >> 16) & 0xFFU);
        ZumaSetPcs (Ufs, ZUMA_RX_LANE_0 + i, Cfg->addr + 4U, (Ticks >> 8) & 0xFFU);
        ZumaSetPcs (Ufs, ZUMA_RX_LANE_0 + i, Cfg->addr + 8U, Ticks & 0xFFU);
        break;
      }
      case PHY_PCS_TX_LR_PRD: {
        UINT32  Ticks = ZumaLineResetTicks (Mclk, ZUMA_TX_LINE_RESET_US);
        ZumaSetPcs (Ufs, ZUMA_TX_LANE_0 + i, Cfg->addr, (Ticks >> 16) & 0xFFU);
        ZumaSetPcs (Ufs, ZUMA_TX_LANE_0 + i, Cfg->addr + 4U, (Ticks >> 8) & 0xFFU);
        ZumaSetPcs (Ufs, ZUMA_TX_LANE_0 + i, Cfg->addr + 8U, Ticks & 0xFFU);
        break;
      }
      case PHY_PMA_COMN:
        MmioWrite32 (Pma + Cfg->addr, Cfg->val);
        break;
      case PHY_PMA_TRSV:
      case PHY_PMA_TRSV_SQ:
      case PHY_PMA_TRSV_LANE1_SQ_OFF:
        MmioWrite32 (Pma + Cfg->addr + ZUMA_PHY_PMA_LANE_OFFSET * i, Cfg->val);
        break;
      case PHY_PLL_WAIT:
        if (!ZumaPollPma (Ufs, Cfg->addr, Cfg->val, ZUMA_TIMEOUT_ITERS)) {
          return UFS_CAL_TIMEOUT;
        }
        break;
      case PHY_CDR_WAIT:
        if (!ZumaPollPma (Ufs, Cfg->addr + ZUMA_PHY_PMA_LANE_OFFSET * i, Cfg->val, ZUMA_TIMEOUT_ITERS)) {
          return UFS_CAL_TIMEOUT;
        }
        break;
      case PHY_EMB_CDR_WAIT:
        if (!ZumaWaitCdr (Ufs, Cfg->addr, Cfg->val, i)) {
          return UFS_CAL_TIMEOUT;
        }
        break;
      case PHY_EMB_CAL_WAIT:
        if (!ZumaPollPma (Ufs, Cfg->addr + ZUMA_PHY_PMA_LANE_OFFSET * i, Cfg->val, 100U)) {
          /* Same non-fatal behavior as kernel ufs30_cal_done_wait */
        }
        break;
      case COMMON_WAIT:
        MicroSecondDelay (Cfg->val);
        break;
      default:
        break;
      }
    }
  }

  return UFS_CAL_NO_ERROR;
}

UfsCalError
UfsCalInit (
  struct UfsCalParam  *Param
  )
{
  if (Param == NULL) {
    return UFS_CAL_INV_ARG;
  }
  return UFS_CAL_NO_ERROR;
}

UfsCalError
UfsCalPreLink (
  struct UfsCalParam  *Param
  )
{
  UfsCalError  Err;

  if ((Param == NULL) || (Param->Host == NULL)) {
    return UFS_CAL_INV_ARG;
  }
  Err = ZumaApplyTable (Param, init_cfg_evt1, NULL);
  ZumaLogMark (0x72, (UINT32)Err);
  return Err;
}

UfsCalError
UfsCalPostLink (
  struct UfsCalParam  *Param
  )
{
  UfsCalError  Err;

  if ((Param == NULL) || (Param->Host == NULL)) {
    return UFS_CAL_INV_ARG;
  }
  Err = ZumaApplyTable (Param, post_init_cfg_evt1, NULL);
  if ((Err == UFS_CAL_NO_ERROR) && (Param->AvailableLane == 2) && (Param->ConnectedRxLane == 1)) {
    Err = ZumaApplyTable (Param, lane1_sq_off, NULL);
  }
  ZumaLogMark (0x73, (UINT32)Err);
  return Err;
}

UfsCalError
UfsCalPrePmc (
  struct UfsCalParam  *Param
  )
{
  struct UfsHost          *Ufs;
  struct ufs_cal_phy_cfg  *Cfg;
  UINT32                   DlErr;
  UfsCalError              Err;

  if ((Param == NULL) || (Param->Host == NULL) || (Param->Pmd == NULL)) {
    return UFS_CAL_INV_ARG;
  }
  Ufs   = (struct UfsHost *)Param->Host;
  DlErr = MmioRead32 ((UINTN)Ufs->UniProAddr + ZUMA_UNIP_DL_ERROR_IRQ_MASK) | ZUMA_PA_ERROR_IND_RECEIVED;
  MmioWrite32 ((UINTN)Ufs->UniProAddr + ZUMA_UNIP_DL_ERROR_IRQ_MASK, DlErr);

  if ((Param->Pmd->Mode == ZUMA_SLOW_MODE) || (Param->Pmd->Mode == ZUMA_SLOWAUTO_MODE)) {
    Cfg = calib_of_pwm;
  } else if (Param->Pmd->HsSeries == ZUMA_PA_HS_MODE_B) {
    Cfg = calib_of_hs_rate_b;
  } else if (Param->Pmd->HsSeries == ZUMA_PA_HS_MODE_A) {
    Cfg = calib_of_hs_rate_a;
  } else {
    return UFS_CAL_INV_ARG;
  }
  Err = ZumaApplyTable (Param, Cfg, Param->Pmd);
  ZumaLogMark (0x74, (UINT32)Err);
  return Err;
}

UfsCalError
UfsCalPostPmc (
  struct UfsCalParam  *Param
  )
{
  struct ufs_cal_phy_cfg  *Cfg;
  UfsCalError              Err;

  if ((Param == NULL) || (Param->Host == NULL) || (Param->Pmd == NULL)) {
    return UFS_CAL_INV_ARG;
  }
  if ((Param->Pmd->Mode == ZUMA_SLOW_MODE) || (Param->Pmd->Mode == ZUMA_SLOWAUTO_MODE)) {
    Cfg = post_calib_of_pwm;
  } else if (Param->Pmd->HsSeries == ZUMA_PA_HS_MODE_B) {
    Cfg = post_calib_of_hs_rate_b;
  } else if (Param->Pmd->HsSeries == ZUMA_PA_HS_MODE_A) {
    Cfg = post_calib_of_hs_rate_a;
  } else {
    return UFS_CAL_INV_ARG;
  }
  Err = ZumaApplyTable (Param, Cfg, Param->Pmd);
  ZumaLogMark (0x75, (UINT32)Err);
  return Err;
}

UINT8
UfsCalGetTargetBoard (
  VOID
  )
{
  return 0;
}
