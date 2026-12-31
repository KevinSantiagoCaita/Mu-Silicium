/*
 * ZumaTouch.sys — Pixel 8 (shiba, Tensor G3 zuma) Goodix Berlin-D SPI
 * touchscreen WDM + VHF driver (Stage T1: hardware probe + multitouch HID).
 *
 * Verified hardware map from shiba_live.dtb:
 *   SPI20 (S3C64XX): 0x111D0000 (0x1000) in pd-hsi0
 *   USI sysreg_hsi0: 0x11020000 + 0x101C (0x1102101C)
 *   ts_irq:          gpn0[0]  (/pinctrl@15060000)
 *   ts_reset:        gpp21[2] (/pinctrl@10C40000)
 *   Touch IC:        goodix,brl-d (SPI Mode 0, 8-bit, 0xF0/0xF1, 3 dummy bytes)
 *   Resolution:      1080 x 2400 (0..1079 x 0..2399), up to 10 contacts
 */

#include <ntddk.h>
#include <vhf.h>
#include "zuma_touch.h"

#define ZUMA_TOUCH_POOL_TAG 'mTuZ'

/* Physical addresses from shiba_live.dtb */
#define ZUMA_SPI20_PA       0x111D0000ULL
#define ZUMA_USI_PAGE_PA    0x11021000ULL
#define ZUMA_USI_OFF        0x01Cu
#define ZUMA_PINCTRL_N_PA   0x15060000ULL
#define ZUMA_PINCTRL_P_PA   0x10C40000ULL
#define ZUMA_ACPM_MBOX_PA   0x15110000ULL
#define ZUMA_ACPM_SRAM_PA   0x15700000ULL
#define ZUMA_ACPM_SRAM_SIZE 0x58000u
#define ZUMA_ACPM_INIT_OFF  0xA000u
#define EXYNOS_MBOX_INTGR1  0x40u

/* Samsung Exynos S3C64XX SPI register offsets */
#define S3C_CH_CFG          0x00u
#define S3C_CLK_CFG         0x04u
#define S3C_MODE_CFG        0x08u
#define S3C_CS_REG          0x0Cu
#define S3C_SPI_INT_EN      0x10u
#define S3C_SPI_STATUS      0x14u
#define S3C_SPI_TX_DATA     0x18u
#define S3C_SPI_RX_DATA     0x1Cu
#define S3C_PACKET_CNT      0x20u
#define S3C_PENDING_CLR     0x24u
#define S3C_SWAP_CFG        0x28u
#define S3C_FB_CLK_SEL      0x2Cu

#define S3C_CLK_EN          (1u << 8)
#define S3C_CLK_VAL         (S3C_CLK_EN | 19u) /* ~5 MHz from 200 MHz ipclk_spi */
#define S3C_PACKET_CNT_EN   (1u << 16)

/* USI v2 wrapper registers (0xC0 = USI_VERSION, 0xC4 = USI_CON, 0xC8 = USI_OPTION) */
#define USI_CON             0xC4u
#define USI_RESET           (1u << 0)
#define USI_OPTION          0xC8u
#define USI_OPT_MASTER      (1u << 0)
#define USI_HWACG_CLKREQ_ON (1u << 1)
#define USI_SW_CONF_SPI     0x2u
#define USI_SW_CONF_I2C     0x4u

#define S3C_CH_TX_ON        (1u << 0)
#define S3C_CH_RX_ON        (1u << 1)
#define S3C_CH_SLAVE        (1u << 4)
#define S3C_CH_SW_RST       (1u << 5)
#define S3C_CH_HS_EN        (1u << 6)
#define S3C_CS_SIG_INACT    (1u << 0)
#define S3C_CS_AUTO         (1u << 1)
#define S3C_CS_NSC_CNT_2    (2u << 4)
#define S3C_MODE_TXDMA_ON   (1u << 1)
#define S3C_MODE_RXDMA_ON   (1u << 2)
#define S3C_MODE_LOOPBACK   (1u << 3)
#define S3C_MODE_TRAILCNT   (0x3FFu << 19)
#define S3C_RX_FIFO_LVL(st) (((st) >> 15) & 0x1FFu)
#define S3C_TX_FIFO_LVL(st) (((st) >> 6) & 0x1FFu)

/* Goodix Berlin-D constants */
#define GOODIX_SPI_WRITE_FLAG      0xF0u
#define GOODIX_SPI_READ_FLAG       0xF1u
#define GOODIX_SPI_READ_DUMMY_D    3u
#define GOODIX_SPI_READ_PREFIX_D   (1u + 4u + GOODIX_SPI_READ_DUMMY_D) /* 8 */
#define GOODIX_FW_VER_ADDR_D       0x10014u
#define GOODIX_IC_INFO_ADDR_D      0x10070u
#define GOODIX_IC_INFO_MAX_LEN     1024u
#define GOODIX_TOUCH_EVENT_BIT     0x80u
#define GOODIX_MAX_TOUCH           10u

#define PANEL_MAX_X                1079u
#define PANEL_MAX_Y                2399u

#define REPORT_ID_TOUCH            0x01u
#define REPORT_ID_MAX_COUNT        0x02u

/* Windows Precision Multitouch HID Report Descriptor (10 fingers, 1080x2400) */
#define TOUCH_CONTACT_DESC \
  0x05, 0x0D,       /* Usage Page (Digitizers) */ \
  0x09, 0x22,       /* Usage (Finger) */ \
  0xA1, 0x02,       /* Collection (Logical) */ \
  0x09, 0x42,       /*   Usage (Tip Switch) */ \
  0x15, 0x00,       /*   Logical Minimum (0) */ \
  0x25, 0x01,       /*   Logical Maximum (1) */ \
  0x75, 0x01,       /*   Report Size (1) */ \
  0x95, 0x01,       /*   Report Count (1) */ \
  0x81, 0x02,       /*   Input (Data, Var, Abs) */ \
  0x95, 0x07,       /*   Report Count (7) - Padding */ \
  0x81, 0x03,       /*   Input (Const, Var, Abs) */ \
  0x75, 0x08,       /*   Report Size (8) */ \
  0x09, 0x51,       /*   Usage (Contact Identifier) */ \
  0x95, 0x01,       /*   Report Count (1) */ \
  0x81, 0x02,       /*   Input (Data, Var, Abs) */ \
  0x05, 0x01,       /*   Usage Page (Generic Desktop) */ \
  0x26, 0x37, 0x04, /*   Logical Maximum (1079) */ \
  0x75, 0x10,       /*   Report Size (16) */ \
  0x55, 0x00,       /*   Unit Exponent (0) */ \
  0x65, 0x00,       /*   Unit (None) */ \
  0x09, 0x30,       /*   Usage (X) */ \
  0x95, 0x01,       /*   Report Count (1) */ \
  0x81, 0x02,       /*   Input (Data, Var, Abs) */ \
  0x26, 0x5F, 0x09, /*   Logical Maximum (2399) */ \
  0x09, 0x31,       /*   Usage (Y) */ \
  0x81, 0x02,       /*   Input (Data, Var, Abs) */ \
  0xC0              /* End Collection */

static UCHAR g_HidReportDescriptor[] = {
  0x05, 0x0D,       /* Usage Page (Digitizers) */
  0x09, 0x04,       /* Usage (Touch Screen) */
  0xA1, 0x01,       /* Collection (Application) */
  0x85, REPORT_ID_TOUCH,
  TOUCH_CONTACT_DESC,
  TOUCH_CONTACT_DESC,
  TOUCH_CONTACT_DESC,
  TOUCH_CONTACT_DESC,
  TOUCH_CONTACT_DESC,
  TOUCH_CONTACT_DESC,
  TOUCH_CONTACT_DESC,
  TOUCH_CONTACT_DESC,
  TOUCH_CONTACT_DESC,
  TOUCH_CONTACT_DESC,
  0x05, 0x0D,       /* Usage Page (Digitizers) */
  0x09, 0x54,       /* Usage (Contact Count) */
  0x95, 0x01,
  0x75, 0x08,
  0x15, 0x00,
  0x25, 0x0A,       /* Logical Maximum (10) */
  0x81, 0x02,       /* Input (Data, Var, Abs) */
  0x09, 0x56,       /* Usage (Scan Time) */
  0x55, 0x0C,       /* Unit Exponent (-4) = 100 us */
  0x66, 0x01, 0x10, /* Unit (Seconds, SI Lin:Time) */
  0x75, 0x10,
  0x27, 0xFF, 0xFF, 0x00, 0x00,
  0x81, 0x02,       /* Input (Data, Var, Abs) */
  0x85, REPORT_ID_MAX_COUNT,
  0x09, 0x55,       /* Usage (Contact Count Maximum) */
  0x95, 0x01,
  0x75, 0x08,
  0x25, 0x0A,
  0xB1, 0x02,       /* Feature (Data, Var, Abs) */
  0xC0              /* End Collection */
};

#pragma pack(push, 1)
typedef struct _HID_CONTACT {
  UCHAR  TipSwitch;
  UCHAR  ContactId;
  USHORT X;
  USHORT Y;
} HID_CONTACT;

typedef struct _HID_TOUCH_REPORT {
  UCHAR       ReportId;
  HID_CONTACT Contacts[GOODIX_MAX_TOUCH];
  UCHAR       ContactCount;
  USHORT      ScanTime;
} HID_TOUCH_REPORT;
#pragma pack(pop)

typedef struct _ZUMA_TOUCH_EXT {
  PDEVICE_OBJECT     Self;
  PDEVICE_OBJECT     Lower;
  UNICODE_STRING     SymLink;
  BOOLEAN            SymLinkCreated;

  PUCHAR             SpiBase;
  PUCHAR             UsiBase;
  PUCHAR             PinNBase;
  PUCHAR             PinPBase;
  PUCHAR             MboxBase;
  PUCHAR             SramBase;

  VHFHANDLE          VhfHandle;
  BOOLEAN            VhfStarted;
  PKTHREAD           PollThread;
  KEVENT             StopEvent;
  BOOLEAN            Stopping;

  USHORT             TouchHeadLen;
  USHORT             PointStructLen;

  ZUMA_TOUCH_STATUS  Status;
} ZUMA_TOUCH_EXT;

static __forceinline ULONG Rd32(PUCHAR Base, ULONG Off) {
  return READ_REGISTER_ULONG((PULONG)(Base + Off));
}
static __forceinline VOID Wr32(PUCHAR Base, ULONG Off, ULONG Val) {
  WRITE_REGISTER_ULONG((PULONG)(Base + Off), Val);
}

static USHORT Le16(const UCHAR *p) {
  return (USHORT)(p[0] | ((USHORT)p[1] << 8));
}
static ULONG Le32(const UCHAR *p) {
  return (ULONG)p[0] | ((ULONG)p[1] << 8) | ((ULONG)p[2] << 16) | ((ULONG)p[3] << 24);
}

static BOOLEAN IsDummyData(const UCHAR *Buf, ULONG Len) {
  ULONG i;
  BOOLEAN All00 = TRUE, AllFF = TRUE;
  for (i = 0; i < Len; i++) {
    if (Buf[i] != 0x00) All00 = FALSE;
    if (Buf[i] != 0xFF) AllFF = FALSE;
    if (!All00 && !AllFF) return FALSE;
  }
  return TRUE;
}

static VOID SpiFlushFifo(ZUMA_TOUCH_EXT *Ext) {
  ULONG Ch, Mode, Loops;

  Ch = Rd32(Ext->SpiBase, S3C_CH_CFG);
  Ch &= ~(S3C_CH_RX_ON | S3C_CH_TX_ON);
  Wr32(Ext->SpiBase, S3C_CH_CFG, Ch);

  Wr32(Ext->SpiBase, S3C_PACKET_CNT, 0u);

  Ch = Rd32(Ext->SpiBase, S3C_CH_CFG);
  Ch |= S3C_CH_SW_RST;
  Ch &= ~(S3C_CH_HS_EN | S3C_CH_SLAVE);
  Wr32(Ext->SpiBase, S3C_CH_CFG, Ch);

  for (Loops = 0; Loops < 1000u; Loops++) {
    if (S3C_TX_FIFO_LVL(Rd32(Ext->SpiBase, S3C_SPI_STATUS)) == 0u) break;
    KeStallExecutionProcessor(1);
  }

  for (Loops = 0; Loops < 1000u; Loops++) {
    if (S3C_RX_FIFO_LVL(Rd32(Ext->SpiBase, S3C_SPI_STATUS)) > 0u) {
      (void)Rd32(Ext->SpiBase, S3C_SPI_RX_DATA);
    } else {
      break;
    }
  }

  Wr32(Ext->SpiBase, S3C_CH_CFG, 0u);

  Mode = Rd32(Ext->SpiBase, S3C_MODE_CFG);
  Mode &= ~(S3C_MODE_TXDMA_ON | S3C_MODE_RXDMA_ON);
  Wr32(Ext->SpiBase, S3C_MODE_CFG, Mode);
}

static BOOLEAN SpiInit(ZUMA_TOUCH_EXT *Ext) {
  if (!Ext->SpiBase) return FALSE;

  Ext->Status.spi_ch_cfg   = Rd32(Ext->SpiBase, S3C_CH_CFG);
  Ext->Status.spi_mode_cfg = Rd32(Ext->SpiBase, S3C_MODE_CFG);
  Ext->Status.spi_status   = Rd32(Ext->SpiBase, S3C_SPI_STATUS);
  Ext->Status.spi_cs_reg   = Rd32(Ext->SpiBase, S3C_CS_REG);

  if (Ext->Status.spi_ch_cfg == 0xFFFFFFFFu) {
    return FALSE;
  }

  /* Pulse USI_CON 1->0 while selecting SPI mode, then enable HWACG CLKREQ */
  Wr32(Ext->SpiBase, USI_CON, 1u);
  KeStallExecutionProcessor(10);
  if (Ext->UsiBase) {
    Wr32(Ext->UsiBase, ZUMA_USI_OFF, USI_SW_CONF_SPI);
    KeStallExecutionProcessor(5);
  }
  Wr32(Ext->SpiBase, USI_CON, 0u);
  Wr32(Ext->SpiBase, USI_OPTION, USI_OPT_MASTER | USI_HWACG_CLKREQ_ON);
  KeStallExecutionProcessor(10);
  if (Ext->UsiBase) {
    Ext->Status.usi_con_after = Rd32(Ext->UsiBase, ZUMA_USI_OFF);
  }
  Ext->Status.usi_ip_con = Rd32(Ext->SpiBase, USI_CON);
  Ext->Status.usi_ip_opt = Rd32(Ext->SpiBase, USI_OPTION);

  /* Match Google s3c64xx_spi_hwinit() (clk_from_cmu = true on exynos_spi_port_config) */
  Wr32(Ext->SpiBase, S3C_CS_REG, S3C_CS_SIG_INACT);
  Wr32(Ext->SpiBase, S3C_SPI_INT_EN, 0u);
  Wr32(Ext->SpiBase, S3C_MODE_CFG, S3C_MODE_TRAILCNT);
  Wr32(Ext->SpiBase, S3C_PACKET_CNT, 0u);
  Wr32(Ext->SpiBase, S3C_PENDING_CLR, 0x1Eu);
  Wr32(Ext->SpiBase, S3C_PENDING_CLR, 0u);
  Wr32(Ext->SpiBase, S3C_SWAP_CFG, 0u);

  SpiFlushFifo(Ext);

  /* Master mode (bit 4 = 0), Mode 0 (CPOL=0, CPHA=0) */
  Wr32(Ext->SpiBase, S3C_CH_CFG, 0u);
  Ext->Status.spi_ch_cfg_after = Rd32(Ext->SpiBase, S3C_CH_CFG);
  Ext->Status.spi_mode_cfg     = Rd32(Ext->SpiBase, S3C_MODE_CFG);

  Ext->Status.probe_stage = ZUMA_TOUCH_STAGE_SPI_OK;
  return TRUE;
}

static BOOLEAN SpiTransferEx(ZUMA_TOUCH_EXT *Ext, const UCHAR *Tx, UCHAR *Rx, ULONG Len, BOOLEAN Loopback) {
  ULONG Done = 0;
  ULONG i;
  ULONG Chunk;

  if (!Ext->SpiBase || Len == 0) return FALSE;

  SpiFlushFifo(Ext);
  Wr32(Ext->SpiBase, S3C_MODE_CFG, S3C_MODE_TRAILCNT | (Loopback ? S3C_MODE_LOOPBACK : 0u));

  /* Match Google spi-s3c64xx.c enable_datapath() 3-write PACKET_CNT sequence */
  Wr32(Ext->SpiBase, S3C_PACKET_CNT, 0u);
  Wr32(Ext->SpiBase, S3C_PACKET_CNT, (Len & 0xFFFFu));
  Wr32(Ext->SpiBase, S3C_PACKET_CNT, S3C_PACKET_CNT_EN | (Len & 0xFFFFu));

  Wr32(Ext->SpiBase, S3C_PENDING_CLR, 0x1Eu);
  Wr32(Ext->SpiBase, S3C_PENDING_CLR, 0u);

  /* Pre-fill first chunk into TX FIFO BEFORE enabling CH_CFG */
  Chunk = (Len > 32u) ? 32u : Len;
  for (i = 0; i < Chunk; i++) {
    Wr32(Ext->SpiBase, S3C_SPI_TX_DATA, Tx ? Tx[i] : 0xFFu);
  }

  /* Enable TX and RX channels (Master, Mode 0), then assert manual CS active-low */
  Wr32(Ext->SpiBase, S3C_CH_CFG, S3C_CH_TX_ON | S3C_CH_RX_ON);
  Wr32(Ext->SpiBase, S3C_CS_REG, 0u);

  if (Loopback) {
    Ext->Status.spi_ch_cfg_xfer   = Rd32(Ext->SpiBase, S3C_CH_CFG);
    Ext->Status.spi_mode_cfg_xfer = Rd32(Ext->SpiBase, S3C_MODE_CFG);
    Ext->Status.spi_pkt_cnt_xfer  = Rd32(Ext->SpiBase, S3C_PACKET_CNT);
  }

  while (Done < Len) {
    ULONG Spin;
    if (Done > 0) {
      Chunk = Len - Done;
      if (Chunk > 32u) Chunk = 32u;
      for (i = 0; i < Chunk; i++) {
        Wr32(Ext->SpiBase, S3C_SPI_TX_DATA, Tx ? Tx[Done + i] : 0xFFu);
      }
    }

    for (i = 0; i < Chunk; i++) {
      ULONG St = 0;
      for (Spin = 0; Spin < 5000u; Spin++) {
        St = Rd32(Ext->SpiBase, S3C_SPI_STATUS);
        if (S3C_RX_FIFO_LVL(St) > 0u) break;
        KeStallExecutionProcessor(1);
      }
      if (S3C_RX_FIFO_LVL(St) == 0u) {
        Ext->Status.spi_status = St;
        Wr32(Ext->SpiBase, S3C_CS_REG, S3C_CS_SIG_INACT);
        SpiFlushFifo(Ext);
        Ext->Status.spi_errors++;
        return FALSE;
      }
      {
        UCHAR b = (UCHAR)(Rd32(Ext->SpiBase, S3C_SPI_RX_DATA) & 0xFFu);
        if (Rx) Rx[Done + i] = b;
      }
    }
    Done += Chunk;
  }

  KeStallExecutionProcessor(2);
  Wr32(Ext->SpiBase, S3C_CS_REG, S3C_CS_SIG_INACT);
  Wr32(Ext->SpiBase, S3C_CH_CFG, 0u);
  Wr32(Ext->SpiBase, S3C_PACKET_CNT, 0u);
  return TRUE;
}

static BOOLEAN SpiTransfer(ZUMA_TOUCH_EXT *Ext, const UCHAR *Tx, UCHAR *Rx, ULONG Len) {
  return SpiTransferEx(Ext, Tx, Rx, Len, FALSE);
}

static BOOLEAN GoodixRead(ZUMA_TOUCH_EXT *Ext, ULONG Addr, UCHAR *Out, ULONG Len) {
  UCHAR Tx[GOODIX_SPI_READ_PREFIX_D + 128];
  UCHAR Rx[GOODIX_SPI_READ_PREFIX_D + 128];
  ULONG Total;

  if (Len > 128) return FALSE;
  Total = GOODIX_SPI_READ_PREFIX_D + Len;
  RtlZeroMemory(Tx, Total);
  Tx[0] = GOODIX_SPI_READ_FLAG;
  Tx[1] = (UCHAR)((Addr >> 24) & 0xFFu);
  Tx[2] = (UCHAR)((Addr >> 16) & 0xFFu);
  Tx[3] = (UCHAR)((Addr >> 8) & 0xFFu);
  Tx[4] = (UCHAR)(Addr & 0xFFu);
  Tx[5] = 0xFFu;
  Tx[6] = 0xFFu;
  Tx[7] = 0xFFu;

  if (!SpiTransfer(Ext, Tx, Rx, Total)) return FALSE;
  RtlCopyMemory(Out, Rx + GOODIX_SPI_READ_PREFIX_D, Len);
  return TRUE;
}

static BOOLEAN GoodixReadLarge(ZUMA_TOUCH_EXT *Ext, ULONG Addr, UCHAR *Out, ULONG Len) {
  ULONG Off = 0;
  while (Off < Len) {
    ULONG Chunk = Len - Off;
    if (Chunk > 128) Chunk = 128;
    if (!GoodixRead(Ext, Addr + Off, Out + Off, Chunk)) return FALSE;
    Off += Chunk;
  }
  return TRUE;
}

static BOOLEAN GoodixWriteByte(ZUMA_TOUCH_EXT *Ext, ULONG Addr, UCHAR Val) {
  UCHAR Tx[6];
  Tx[0] = GOODIX_SPI_WRITE_FLAG;
  Tx[1] = (UCHAR)((Addr >> 24) & 0xFFu);
  Tx[2] = (UCHAR)((Addr >> 16) & 0xFFu);
  Tx[3] = (UCHAR)((Addr >> 8) & 0xFFu);
  Tx[4] = (UCHAR)(Addr & 0xFFu);
  Tx[5] = Val;
  return SpiTransfer(Ext, Tx, NULL, sizeof(Tx));
}

static BOOLEAN ParseIcInfoMisc(
  const UCHAR *Data,
  USHORT Length,
  ULONG *OutAddr,
  USHORT *OutHeadLen,
  USHORT *OutPointLen
) {
  /*
   * Matches Pixel 8 goodix_ts_core.h goodix_ic_info_misc:
   *   le16 length (2) + ic_info_version (16) + ic_info_feature (10)
   *   + drv_num/sen_num/button_num/force_num (4)
   *   + 5 variable LE16 param arrays (active_scan_rate, mutual_freq,
   *     self_tx_freq, self_rx_freq, stylus_freq)
   *   + ic_info_misc:
   *       touch_data_addr     at offset 44 (u32)
   *       touch_data_head_len at offset 48 (u16)
   *       point_struct_len    at offset 50 (u16)
   */
  ULONG Off = 2 + 16 + 10 + 4;
  USHORT hl, pl;
  int i;
  if (Off >= Length) return FALSE;
  for (i = 0; i < 5; i++) {
    UCHAR Num = Data[Off++];
    Off += (ULONG)Num * 2u;
    if (Off >= Length) return FALSE;
  }
  if (Off + 52 > Length) return FALSE;
  *OutAddr = Le32(Data + Off + 44);
  hl = Le16(Data + Off + 48);
  pl = Le16(Data + Off + 50);
  *OutHeadLen  = (hl >= 8 && hl <= 32) ? hl : 8u;
  *OutPointLen = (pl >= 8 && pl <= 32) ? pl : 8u;
  return (*OutAddr != 0);
}

static VOID GoodixProbe(ZUMA_TOUCH_EXT *Ext) {
  UCHAR LenBuf[2] = { 0, 0 };
  USHORT IcLen;
  PUCHAR IcBuf;

  if (!GoodixRead(Ext, GOODIX_FW_VER_ADDR_D, Ext->Status.fw_raw, sizeof(Ext->Status.fw_raw))) {
    return;
  }
  if (IsDummyData(Ext->Status.fw_raw, sizeof(Ext->Status.fw_raw))) {
    return;
  }
  Ext->Status.probe_stage = ZUMA_TOUCH_STAGE_FW_OK;

  if (!GoodixRead(Ext, GOODIX_IC_INFO_ADDR_D, LenBuf, 2)) {
    return;
  }
  IcLen = Le16(LenBuf);
  Ext->Status.ic_info_len = IcLen;
  if (IcLen == 0 || IcLen >= GOODIX_IC_INFO_MAX_LEN) {
    return;
  }

  IcBuf = (PUCHAR)ExAllocatePoolWithTag(NonPagedPoolNx, IcLen, ZUMA_TOUCH_POOL_TAG);
  if (!IcBuf) return;

  if (GoodixReadLarge(Ext, GOODIX_IC_INFO_ADDR_D, IcBuf, IcLen) &&
      !IsDummyData(IcBuf, IcLen)) {
    ULONG Addr = 0;
    USHORT HeadLen = 8, PtLen = 8;
    if (ParseIcInfoMisc(IcBuf, IcLen, &Addr, &HeadLen, &PtLen)) {
      Ext->Status.touch_data_addr = Addr;
      Ext->TouchHeadLen = HeadLen;
      Ext->PointStructLen = PtLen;
      Ext->Status.reserved0 = PtLen;
      Ext->Status.probe_stage = ZUMA_TOUCH_STAGE_IC_INFO_OK;
    }
  }
  ExFreePoolWithTag(IcBuf, ZUMA_TOUCH_POOL_TAG);
}

static VOID TouchEvtGetFeature(
  PVOID VhfClientContext,
  VHFOPERATIONHANDLE VhfOperationHandle,
  PVOID VhfOperationContext,
  PHID_XFER_PACKET HidTransferPacket
) {
  UNREFERENCED_PARAMETER(VhfClientContext);
  UNREFERENCED_PARAMETER(VhfOperationContext);
  NTSTATUS St = STATUS_NOT_SUPPORTED;
  if (HidTransferPacket->reportId == REPORT_ID_MAX_COUNT &&
      HidTransferPacket->reportBufferLen >= 2) {
    HidTransferPacket->reportBuffer[0] = REPORT_ID_MAX_COUNT;
    HidTransferPacket->reportBuffer[1] = GOODIX_MAX_TOUCH;
    St = STATUS_SUCCESS;
  }
  VhfAsyncOperationComplete(VhfOperationHandle, St);
}

static VOID TouchPollTimerCb(PEX_TIMER Timer, PVOID Context) {
  PKEVENT TickEv = (PKEVENT)Context;
  UNREFERENCED_PARAMETER(Timer);
  if (TickEv != NULL) {
    KeSetEvent(TickEv, IO_NO_INCREMENT, FALSE);
  }
}

static VOID TouchPollThread(PVOID Context) {
  ZUMA_TOUCH_EXT *Ext = (ZUMA_TOUCH_EXT *)Context;
  LARGE_INTEGER Delay, QpcFreq, StartQpc, LastActiveQpc, LastFallbackQpc;
  KEVENT TickEvent;
  PEX_TIMER HiResTimer = NULL;
  PVOID WaitObjs[2];
  BOOLEAN FastMode = FALSE;
  UCHAR Buf[32 + GOODIX_MAX_TOUCH * 32 + 4];
  HID_TOUCH_REPORT Report;

  KeSetPriorityThread(KeGetCurrentThread(), HIGH_PRIORITY);
  StartQpc = KeQueryPerformanceCounter(&QpcFreq);
  if (QpcFreq.QuadPart <= 0) {
    QpcFreq.QuadPart = 10000000LL;
  }
  LastActiveQpc = StartQpc;
  LastFallbackQpc = StartQpc;

  Delay.QuadPart = -160000LL; /* 16 ms idle poll fallback */
  KeInitializeEvent(&TickEvent, SynchronizationEvent, FALSE);
  HiResTimer = ExAllocateTimer(TouchPollTimerCb, &TickEvent, EX_TIMER_HIGH_RESOLUTION);
  if (HiResTimer != NULL) {
    /* Start in cool 16 ms idle mode; jump to 4 ms (250 Hz) as soon as touch/IRQ goes active */
    ExSetTimer(HiResTimer, -160000LL, 16, NULL);
  }
  WaitObjs[0] = &TickEvent;
  WaitObjs[1] = &Ext->StopEvent;

  while (!Ext->Stopping) {
    ULONG HeadLen = Ext->TouchHeadLen ? Ext->TouchHeadLen : 8u;
    ULONG PtLen   = Ext->PointStructLen ? Ext->PointStructLen : 8u;
    ULONG InitLen = HeadLen + 2u * PtLen + 2u;
    LARGE_INTEGER Now;
    BOOLEAN IrqAsserted = TRUE;
    BOOLEAN IdleElapsed;

    if (HiResTimer != NULL) {
      NTSTATUS Ws = KeWaitForMultipleObjects(2, WaitObjs, WaitAny, Executive, KernelMode, FALSE, NULL, NULL);
      if (Ws == STATUS_WAIT_1 || Ext->Stopping) break;
    } else {
      KeWaitForSingleObject(&Ext->StopEvent, Executive, KernelMode, FALSE, &Delay);
      if (Ext->Stopping) break;
    }

    Now = KeQueryPerformanceCounter(NULL);
    IdleElapsed = (((Now.QuadPart - LastActiveQpc.QuadPart) * 1000LL) / QpcFreq.QuadPart) >= 200LL;

    /* Gate SPI reads on Goodix active-LOW ts_irq (gpn0[0] = PinNBase+0x04 bit 0) when idle */
    if (Ext->PinNBase != NULL) {
      IrqAsserted = ((Rd32(Ext->PinNBase, 0x04u) & 1u) == 0u);
    }
    if (IdleElapsed && !IrqAsserted) {
      /* Safety fallback SPI poll only once every 250 ms while idle */
      if ((((Now.QuadPart - LastFallbackQpc.QuadPart) * 1000LL) / QpcFreq.QuadPart) < 250LL) {
        if (FastMode && HiResTimer != NULL) {
          ExSetTimer(HiResTimer, -160000LL, 16, NULL);
          FastMode = FALSE;
        }
        continue;
      }
      LastFallbackQpc = Now;
    } else if (IrqAsserted) {
      LastActiveQpc = Now;
      if (!FastMode && HiResTimer != NULL) {
        ExSetTimer(HiResTimer, -40000LL, 4, NULL);
        FastMode = TRUE;
      }
    }

    Ext->Status.poll_count++;
    if (!GoodixReadLarge(Ext, Ext->Status.touch_data_addr, Buf, InitLen)) {
      continue;
    }

    Ext->Status.last_status = Buf[0];
    if ((Buf[0] & GOODIX_TOUCH_EVENT_BIT) == 0) {
      continue;
    }

    UCHAR Count = Buf[2] & 0x0Fu;
    if (Count > GOODIX_MAX_TOUCH) Count = GOODIX_MAX_TOUCH;

    if (Count > 2) {
      GoodixReadLarge(Ext, Ext->Status.touch_data_addr + HeadLen + 2u * PtLen,
                      Buf + HeadLen + 2u * PtLen, (Count - 2u) * PtLen);
    }

    /* Acknowledge event */
    GoodixWriteByte(Ext, Ext->Status.touch_data_addr, 0x00);

    RtlZeroMemory(&Report, sizeof(Report));
    Report.ReportId = REPORT_ID_TOUCH;
    Report.ContactCount = Count;
    {
      LARGE_INTEGER Now = KeQueryPerformanceCounter(NULL);
      LONGLONG Ticks100us = ((Now.QuadPart - StartQpc.QuadPart) * 10000LL) / QpcFreq.QuadPart;
      Report.ScanTime = (USHORT)(Ticks100us & 0xFFFFLL);
    }

    for (UCHAR i = 0; i < Count; i++) {
      const UCHAR *Pt = Buf + HeadLen + i * PtLen;
      UCHAR Id = (Pt[0] >> 4) & 0x0Fu;
      USHORT X = Le16(Pt + 2);
      USHORT Y = Le16(Pt + 4);
      if (X > PANEL_MAX_X) X = PANEL_MAX_X;
      if (Y > PANEL_MAX_Y) Y = PANEL_MAX_Y;
      Report.Contacts[i].TipSwitch = 1;
      Report.Contacts[i].ContactId = Id;
      Report.Contacts[i].X = X;
      Report.Contacts[i].Y = Y;
      if (i == 0) {
        Ext->Status.last_x = X;
        Ext->Status.last_y = Y;
      }
    }
    Ext->Status.last_count = Count;
    Ext->Status.touch_events++;

    if (Ext->VhfHandle) {
      HID_XFER_PACKET Pkt;
      Pkt.reportId = REPORT_ID_TOUCH;
      Pkt.reportBuffer = (PUCHAR)&Report;
      Pkt.reportBufferLen = sizeof(Report);
      VhfReadReportSubmit(Ext->VhfHandle, &Pkt);
    }
  }

  if (HiResTimer != NULL) {
    ExDeleteTimer(HiResTimer, TRUE, TRUE, NULL);
    HiResTimer = NULL;
  }
  PsTerminateSystemThread(STATUS_SUCCESS);
}

static BOOLEAN AcpmPmicXfer(
  ZUMA_TOUCH_EXT *Ext,
  ULONG Ch2Desc,
  UCHAR Type,
  UCHAR Reg,
  UCHAR Func,
  UCHAR Val,
  ULONG *OutRxd0,
  ULONG *OutRxd1
) {
  static ULONG s_Seq = 0;
  ULONG TxRearOff  = Rd32(Ext->SramBase, Ch2Desc + 0x10u);
  ULONG TxFrontOff = Rd32(Ext->SramBase, Ch2Desc + 0x14u);
  ULONG TxBaseOff  = Rd32(Ext->SramBase, Ch2Desc + 0x18u);
  ULONG RxRearOff  = Rd32(Ext->SramBase, Ch2Desc + 0x28u);
  ULONG RxFrontOff = Rd32(Ext->SramBase, Ch2Desc + 0x2Cu);
  ULONG RxBaseOff  = Rd32(Ext->SramBase, Ch2Desc + 0x30u);
  ULONG Qlen       = Rd32(Ext->SramBase, Ch2Desc + 0x34u);
  ULONG Mlen       = Rd32(Ext->SramBase, Ch2Desc + 0x38u);
  ULONG Front, NextFront, Slot, Spin;
  ULONG Seq;

  if (Qlen == 0 || Qlen > 64u || Mlen < 16u || Mlen > 64u ||
      TxRearOff >= ZUMA_ACPM_SRAM_SIZE || TxFrontOff >= ZUMA_ACPM_SRAM_SIZE ||
      TxBaseOff >= ZUMA_ACPM_SRAM_SIZE || RxRearOff >= ZUMA_ACPM_SRAM_SIZE ||
      RxFrontOff >= ZUMA_ACPM_SRAM_SIZE || RxBaseOff >= ZUMA_ACPM_SRAM_SIZE ||
      TxBaseOff + Qlen * Mlen > ZUMA_ACPM_SRAM_SIZE ||
      RxBaseOff + Qlen * Mlen > ZUMA_ACPM_SRAM_SIZE) {
    return FALSE;
  }

  s_Seq = (s_Seq % 63u) + 1u;
  Seq = s_Seq;

  Front = Rd32(Ext->SramBase, TxFrontOff);
  NextFront = (Front + 1u) % Qlen;
  Slot = TxBaseOff + Front * Mlen;

  /* speedy_chan=0, type, reg, seq */
  Wr32(Ext->SramBase, Slot + 0x00u, (Seq << 16) | ((ULONG)Type << 8) | (ULONG)Reg);
  Wr32(Ext->SramBase, Slot + 0x04u, ((ULONG)Val << 8) | (ULONG)Func);
  Wr32(Ext->SramBase, Slot + 0x08u, 0u);
  Wr32(Ext->SramBase, Slot + 0x0Cu, 0u);
  KeMemoryBarrier();
  Wr32(Ext->SramBase, TxFrontOff, NextFront);
  KeMemoryBarrier();
  Wr32(Ext->MboxBase, EXYNOS_MBOX_INTGR1, (1u << 2));

  for (Spin = 0; Spin < 2500u; Spin++) {
    ULONG RxFront = Rd32(Ext->SramBase, RxFrontOff);
    ULONG RxRear  = Rd32(Ext->SramBase, RxRearOff);
    if (RxFront != RxRear) {
      ULONG RSlot = RxBaseOff + RxRear * Mlen;
      ULONG R0 = Rd32(Ext->SramBase, RSlot + 0x00u);
      ULONG R1 = Rd32(Ext->SramBase, RSlot + 0x04u);
      Wr32(Ext->SramBase, RxRearOff, RxFront);
      if (OutRxd0) *OutRxd0 = R0;
      if (OutRxd1) *OutRxd1 = R1;
      return TRUE;
    }
    KeStallExecutionProcessor(20);
  }
  return FALSE;
}

static VOID EnableLdoIfOff(ZUMA_TOUCH_EXT *Ext, ULONG Ch2Desc, UCHAR Reg, uint32_t *OutLog, BOOLEAN *TurnedOn) {
  ULONG R0 = 0, R1 = 0;
  UCHAR Before = 0, After = 0;
  if (!AcpmPmicXfer(Ext, Ch2Desc, 1u /* S2MPG14_PM */, Reg, 0u /* READ */, 0u, &R0, &R1)) {
    *OutLog = 0xFFFFFFFFu;
    return;
  }
  Before = (UCHAR)((R1 >> 8) & 0xFFu);
  After = Before;
  if ((Before & 0xC0u) != 0xC0u) {
    UCHAR Want = (UCHAR)(Before | 0xC0u);
    if (AcpmPmicXfer(Ext, Ch2Desc, 1u, Reg, 1u /* WRITE */, Want, &R0, &R1)) {
      *TurnedOn = TRUE;
      if (AcpmPmicXfer(Ext, Ch2Desc, 1u, Reg, 0u /* READ */, 0u, &R0, &R1)) {
        After = (UCHAR)((R1 >> 8) & 0xFFu);
      }
    }
  }
  *OutLog = ((uint32_t)Before << 16) | (uint32_t)After;
}

static VOID EnableUsi2ClocksEx(
  ZUMA_TOUCH_EXT *Ext,
  ULONG MuxVal,
  ULONG DivVal,
  ULONG QchVal,
  ULONG GateVal,
  ZUMA_SPI_TEST_OUT *OptOut
) {
  /*
   * Touch ONLY the exact verified USI2_HSI0 offsets from cal-if/zuma/cmucal-sfr.c
   * (CMU_HSI0 = 0x11000000). Never sweep!
   * Read-only: 0x0680 (PLL_CON0_MUX_CLKCMU_HSI0_PERI_USER), 0x0800 (CONTROLLER_OPTION).
   * SAFETY: Always keep QCH CLOCK_REQ (bit 1) = 1 and NEVER gate PCLK (0x2100)!
   */
  PHYSICAL_ADDRESS Pa;
  PUCHAR Cmu;
  ULONG Spin;
  ULONG Ipclk, Gate, Mux, Div, Qch, Pclk, Rst;

  QchVal |= 0x2u;

  Pa.QuadPart = 0x11000000ULL;
  Cmu = (PUCHAR)MmMapIoSpace(Pa, 0x4000, MmNonCached);
  if (!Cmu) return;

  /* 1. Keep PCLK (0x2100) ungated (never 0x00100000) */
  Wr32(Cmu, 0x2100u, (GateVal != 0u) ? 0x00300000u : 0x00000000u);

  /* 2. Apply GateVal to GATE (0x2120), IPCLK (0x20FC), RSTNSYNC (0x20BC) */
  Wr32(Cmu, 0x2120u, GateVal);
  Wr32(Cmu, 0x20FCu, GateVal);
  Wr32(Cmu, 0x20BCu, GateVal);

  /* 3. QCH_CON_USI2_HSI0_QCH (CLOCK_REQ guaranteed 1) */
  Wr32(Cmu, 0x30CCu, QchVal);

  /* 4. MUX_CLK_HSI0_USI2 (0=PERI_USER, 1=OSCCLK_HSI0), AUTO_CLKGATING=0; wait BUSY==0 */
  Wr32(Cmu, 0x101Cu, MuxVal & 1u);
  for (Spin = 0; Spin < 1000u; Spin++) {
    if ((Rd32(Cmu, 0x101Cu) & (1u << 16)) == 0u) break;
    KeStallExecutionProcessor(1);
  }

  /* 5. DIV_CLK_HSI0_USI2 (0..15), AUTO_CLKGATING=0; wait BUSY==0 */
  Wr32(Cmu, 0x181Cu, DivVal & 0xFu);
  for (Spin = 0; Spin < 1000u; Spin++) {
    if ((Rd32(Cmu, 0x181Cu) & (1u << 16)) == 0u) break;
    KeStallExecutionProcessor(1);
  }

  KeStallExecutionProcessor(20);
  Ipclk = Rd32(Cmu, 0x20FCu);
  Gate  = Rd32(Cmu, 0x2120u);
  Mux   = Rd32(Cmu, 0x101Cu);
  Div   = Rd32(Cmu, 0x181Cu);
  Qch   = Rd32(Cmu, 0x30CCu);
  Pclk  = Rd32(Cmu, 0x2100u);
  Rst   = Rd32(Cmu, 0x20BCu);

  Ext->Status.cmu_ipclk_after = Ipclk;
  Ext->Status.cmu_gate_after  = Gate;
  Ext->Status.cmu_mux_after   = Mux;
  Ext->Status.cmu_div_after   = Div;
  Ext->Status.cmu_qch_after   = Qch;
  Ext->Status.cmu_peri_user   = Rd32(Cmu, 0x0680u);
  Ext->Status.cmu_ctrl_opt    = Rd32(Cmu, 0x0800u);

  if (OptOut) {
    OptOut->cmu_mux      = Mux;
    OptOut->cmu_div      = Div;
    OptOut->cmu_qch      = Qch;
    OptOut->cmu_ipclk    = Ipclk;
    OptOut->cmu_pclk     = Pclk;
    OptOut->cmu_rstnsync = Rst;
  }

  MmUnmapIoSpace(Cmu, 0x4000);
}

static VOID EnableUsi2Clocks(ZUMA_TOUCH_EXT *Ext) {
  /* Default: OSCCLK_HSI0 (1), DIV=0, QCH=0x6, GateVal=0x00000000 (MANUAL=0, AUTO_CG=0) */
  EnableUsi2ClocksEx(Ext, 1u, 0u, 0x6u, 0x00000000u, NULL);
}

static VOID RunSpiTest(ZUMA_TOUCH_EXT *Ext, const ZUMA_SPI_TEST_IN *In, ZUMA_SPI_TEST_OUT *Out) {
  const UCHAR LbTx[4] = { 0xA5u, 0x5Au, 0x12u, 0x34u };
  UCHAR LbRx[4] = { 0, 0, 0, 0 };
  ULONG i, Spin;
  ULONG St = 0;
  BOOLEAN TimedOut = FALSE;

  RtlZeroMemory(Out, sizeof(*Out));
  EnableUsi2ClocksEx(Ext, In->mux_val, In->div_val, In->qch_val, In->gate_val, Out);

  /* Mode 99: USI2 UART internal loopback clock proof */
  if (In->cs_mode == 99u) {
    Wr32(Ext->SpiBase, USI_CON, 1u);
    KeStallExecutionProcessor(10);
    if (Ext->UsiBase) {
      Wr32(Ext->UsiBase, ZUMA_USI_OFF, 0x1u); /* USI_SW_CONF_UART */
      KeStallExecutionProcessor(5);
    }
    Wr32(Ext->SpiBase, USI_CON, 0u);
    Wr32(Ext->SpiBase, USI_OPTION, In->usi_opt);
    KeStallExecutionProcessor(10);

    Wr32(Ext->SpiBase, 0x00u, 0x03u); /* ULCON: 8N1 */
    Wr32(Ext->SpiBase, 0x08u, 0x06u); /* UFCON: reset FIFOs, FIFO off */
    Wr32(Ext->SpiBase, 0x28u, 0x01u); /* UBRDIV = 1 */
    Wr32(Ext->SpiBase, 0x2Cu, 0x00u); /* UFRACVAL = 0 */
    Wr32(Ext->SpiBase, 0x04u, 0x25u); /* UCON: loopback (bit 5) + TX/RX poll */
    KeStallExecutionProcessor(5);
    Wr32(Ext->SpiBase, 0x20u, 0x5Au); /* UTXH = 0x5A */

    for (Spin = 0; Spin < 5000u; Spin++) {
      St = Rd32(Ext->SpiBase, 0x10u); /* UTRSTAT */
      if ((St & 1u) != 0u) break;
      KeStallExecutionProcessor(1);
    }
    Out->lb_status = St;
    if ((St & 1u) != 0u) {
      ULONG Rx = Rd32(Ext->SpiBase, 0x24u) & 0xFFu;
      Out->loopback_rx = Rx;
      Out->loopback_ok = (Rx == 0x5Au) ? 1u : 2u;
    } else {
      Out->loopback_ok = 0u;
    }
    for (i = 0; i < 12u; i++) {
      if (i == 9u) {
        Out->spi_regs[i] = 0u; /* skip 0x24 URXH */
      } else {
        Out->spi_regs[i] = Rd32(Ext->SpiBase, i * 4u);
      }
    }
    Out->usi_ver = Rd32(Ext->SpiBase, 0xC0u);
    Out->usi_con = Rd32(Ext->SpiBase, 0xC4u);
    Out->usi_opt = Rd32(Ext->SpiBase, 0xC8u);

    /* Restore SPI mode cleanly */
    Wr32(Ext->SpiBase, USI_CON, 1u);
    KeStallExecutionProcessor(10);
    if (Ext->UsiBase) {
      Wr32(Ext->UsiBase, ZUMA_USI_OFF, USI_SW_CONF_SPI);
      KeStallExecutionProcessor(5);
    }
    Wr32(Ext->SpiBase, USI_CON, 0u);
    return;
  }

  if (In->pulse_usi) {
    Wr32(Ext->SpiBase, USI_CON, 1u);
    KeStallExecutionProcessor(10);
    if (Ext->UsiBase) {
      Wr32(Ext->UsiBase, ZUMA_USI_OFF, USI_SW_CONF_SPI);
      KeStallExecutionProcessor(5);
    }
    Wr32(Ext->SpiBase, USI_CON, 0u);
  }
  Wr32(Ext->SpiBase, USI_OPTION, In->usi_opt);
  KeStallExecutionProcessor(10);

  if (In->cs_mode >= 10u && In->cs_mode <= 13u) {
    ULONG Mode = S3C_MODE_TRAILCNT;
    if (In->cs_mode == 10u) {
      Wr32(Ext->SpiBase, USI_CON, 1u);
      KeStallExecutionProcessor(10);
      Wr32(Ext->SpiBase, USI_CON, 0u);
      Wr32(Ext->SpiBase, USI_OPTION, 0u);
      KeStallExecutionProcessor(10);
      Mode |= S3C_MODE_LOOPBACK;
      Wr32(Ext->SpiBase, S3C_MODE_CFG, Mode);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, 0u);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, 4u);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, S3C_PACKET_CNT_EN | 4u);
      Wr32(Ext->SpiBase, S3C_CS_REG, S3C_CS_SIG_INACT | S3C_CS_NSC_CNT_2 | S3C_CS_AUTO);
      for (i = 0; i < 4u; i++) Wr32(Ext->SpiBase, S3C_SPI_TX_DATA, LbTx[i]);
      Wr32(Ext->SpiBase, S3C_CH_CFG, S3C_CH_TX_ON | S3C_CH_RX_ON);
    } else if (In->cs_mode == 11u || In->cs_mode == 13u) {
      SpiFlushFifo(Ext);
      Mode |= (2u << 29) | (2u << 17) | ((In->cs_mode == 11u) ? S3C_MODE_LOOPBACK : 0u);
      Wr32(Ext->SpiBase, S3C_MODE_CFG, Mode);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, 0u);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, 1u);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, S3C_PACKET_CNT_EN | 1u);
      if (In->cs_mode == 11u) {
        Wr32(Ext->SpiBase, S3C_CS_REG, S3C_CS_SIG_INACT | S3C_CS_NSC_CNT_2 | S3C_CS_AUTO);
      }
      Wr32(Ext->SpiBase, S3C_SPI_TX_DATA, 0x34125AA5u);
      Wr32(Ext->SpiBase, S3C_CH_CFG, S3C_CH_TX_ON | S3C_CH_RX_ON);
      if (In->cs_mode == 13u) {
        Wr32(Ext->SpiBase, S3C_CS_REG, 0u);
      }
    } else { /* cs_mode == 12 */
      SpiFlushFifo(Ext);
      Wr32(Ext->SpiBase, S3C_SPI_INT_EN, 0x7Fu);
      Wr32(Ext->SpiBase, S3C_FB_CLK_SEL, 0x03u);
      Mode |= S3C_MODE_LOOPBACK;
      Wr32(Ext->SpiBase, S3C_MODE_CFG, Mode);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, 0u);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, 4u);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, S3C_PACKET_CNT_EN | 4u);
      Wr32(Ext->SpiBase, S3C_CS_REG, S3C_CS_SIG_INACT | S3C_CS_NSC_CNT_2 | S3C_CS_AUTO);
      for (i = 0; i < 4u; i++) Wr32(Ext->SpiBase, S3C_SPI_TX_DATA, LbTx[i]);
      Wr32(Ext->SpiBase, S3C_CH_CFG, 0x0Fu); /* CPOL|CPHA|RX|TX */
    }

    if (In->cs_mode == 11u || In->cs_mode == 13u) {
      St = 0u;
      for (Spin = 0; Spin < 5000u; Spin++) {
        St = Rd32(Ext->SpiBase, S3C_SPI_STATUS);
        if (S3C_RX_FIFO_LVL(St) > 0u) break;
        KeStallExecutionProcessor(1);
      }
      Out->lb_status = St;
      if (S3C_RX_FIFO_LVL(St) > 0u) {
        ULONG RxW = Rd32(Ext->SpiBase, S3C_SPI_RX_DATA);
        Out->loopback_rx = RxW;
        Out->loopback_ok = (RxW == 0x34125AA5u) ? 1u : 2u;
      }
    } else {
      for (i = 0; i < 4u; i++) {
        St = 0u;
        for (Spin = 0; Spin < 5000u; Spin++) {
          St = Rd32(Ext->SpiBase, S3C_SPI_STATUS);
          if (S3C_RX_FIFO_LVL(St) > 0u) break;
          KeStallExecutionProcessor(1);
        }
        if (S3C_RX_FIFO_LVL(St) == 0u) { TimedOut = TRUE; break; }
        LbRx[i] = (UCHAR)(Rd32(Ext->SpiBase, S3C_SPI_RX_DATA) & 0xFFu);
      }
      Out->lb_status = St;
      if (!TimedOut) {
        Out->loopback_rx = (ULONG)LbRx[0] | ((ULONG)LbRx[1] << 8) |
                           ((ULONG)LbRx[2] << 16) | ((ULONG)LbRx[3] << 24);
        Out->loopback_ok = (LbRx[0] == 0xA5u && LbRx[1] == 0x5Au &&
                            LbRx[2] == 0x12u && LbRx[3] == 0x34u) ? 1u : 2u;
      }
    }
    for (i = 0; i < 12u; i++) {
      Out->spi_regs[i] = (i == 7u) ? 0u : Rd32(Ext->SpiBase, i * 4u);
    }
    Out->usi_ver = Rd32(Ext->SpiBase, 0xC0u);
    Out->usi_con = Rd32(Ext->SpiBase, 0xC4u);
    Out->usi_opt = Rd32(Ext->SpiBase, 0xC8u);
    Wr32(Ext->SpiBase, S3C_SPI_INT_EN, 0u);
    Wr32(Ext->SpiBase, S3C_FB_CLK_SEL, 0u);
    Wr32(Ext->SpiBase, S3C_CS_REG, S3C_CS_SIG_INACT);
    SpiFlushFifo(Ext);
    return;
  }

  if (In->cs_mode >= 14u && In->cs_mode <= 17u) {
    ULONG Mode = S3C_MODE_TRAILCNT | S3C_MODE_LOOPBACK;
    if (In->cs_mode == 16u) {
      /* Sibling SPI21 / USI3_HSI0 (0x111E0000) */
      PHYSICAL_ADDRESS CmuPa, Spi21Pa;
      PUCHAR Cmu, Spi21;
      ULONG Loops;
      CmuPa.QuadPart = 0x11000000ULL;
      Spi21Pa.QuadPart = 0x111E0000ULL;
      Cmu = (PUCHAR)MmMapIoSpace(CmuPa, 0x4000, MmNonCached);
      Spi21 = (PUCHAR)MmMapIoSpace(Spi21Pa, 0x1000, MmNonCached);
      if (!Cmu || !Spi21) {
        if (Cmu) MmUnmapIoSpace(Cmu, 0x4000);
        if (Spi21) MmUnmapIoSpace(Spi21, 0x1000);
        Out->loopback_ok = 0xEEu;
        return;
      }

      /* Ungate ONLY verified USI3_HSI0 offsets from cmucal-sfr.c */
      Wr32(Cmu, 0x2108u, 0u);   /* PCLK */
      Wr32(Cmu, 0x2124u, 0u);   /* GATE */
      Wr32(Cmu, 0x2104u, 0u);   /* IPCLK */
      Wr32(Cmu, 0x20D0u, 0u);   /* RSTNSYNC */
      Wr32(Cmu, 0x30D0u, 0x6u); /* QCH, CLOCK_REQ=1 */
      Wr32(Cmu, 0x1020u, 1u);   /* MUX = OSCCLK_HSI0 */
      for (Spin = 0; Spin < 1000u; Spin++) {
        if ((Rd32(Cmu, 0x1020u) & (1u << 16)) == 0u) break;
        KeStallExecutionProcessor(1);
      }
      Wr32(Cmu, 0x1820u, 0u);   /* DIV = 0 */
      for (Spin = 0; Spin < 1000u; Spin++) {
        if ((Rd32(Cmu, 0x1820u) & (1u << 16)) == 0u) break;
        KeStallExecutionProcessor(1);
      }
      KeStallExecutionProcessor(20);
      Out->cmu_mux      = Rd32(Cmu, 0x1020u);
      Out->cmu_div      = Rd32(Cmu, 0x1820u);
      Out->cmu_qch      = Rd32(Cmu, 0x30D0u);
      Out->cmu_ipclk    = Rd32(Cmu, 0x2104u);
      Out->cmu_pclk     = Rd32(Cmu, 0x2108u);
      Out->cmu_rstnsync = Rd32(Cmu, 0x20D0u);

      /* I2C -> USI_CON=0 -> SPI on USI3_HSI0 (0x11021020) */
      if (Ext->UsiBase) {
        Wr32(Ext->UsiBase, 0x020u, USI_SW_CONF_I2C);
        KeStallExecutionProcessor(10);
      }
      Wr32(Spi21, USI_CON, 0u);
      KeStallExecutionProcessor(10);
      if (Ext->UsiBase) {
        Wr32(Ext->UsiBase, 0x020u, USI_SW_CONF_SPI);
        KeStallExecutionProcessor(10);
      }
      Wr32(Spi21, USI_OPTION, In->usi_opt);
      KeStallExecutionProcessor(10);

      /* Flush SPI21 */
      Wr32(Spi21, S3C_CH_CFG, S3C_CH_SW_RST);
      for (Loops = 0; Loops < 1000u; Loops++) {
        if (S3C_TX_FIFO_LVL(Rd32(Spi21, S3C_SPI_STATUS)) == 0u) break;
        KeStallExecutionProcessor(1);
      }
      Wr32(Spi21, S3C_CH_CFG, 0u);

      /* 4-byte self-loopback on SPI21 */
      Wr32(Spi21, S3C_MODE_CFG, Mode);
      Wr32(Spi21, S3C_PACKET_CNT, 0u);
      Wr32(Spi21, S3C_PACKET_CNT, 4u);
      Wr32(Spi21, S3C_PACKET_CNT, S3C_PACKET_CNT_EN | 4u);
      Wr32(Spi21, S3C_CS_REG, S3C_CS_SIG_INACT | S3C_CS_NSC_CNT_2 | S3C_CS_AUTO);
      for (i = 0; i < 4u; i++) Wr32(Spi21, S3C_SPI_TX_DATA, LbTx[i]);
      Wr32(Spi21, S3C_CH_CFG, S3C_CH_TX_ON | S3C_CH_RX_ON);

      for (i = 0; i < 4u; i++) {
        St = 0u;
        for (Spin = 0; Spin < 5000u; Spin++) {
          St = Rd32(Spi21, S3C_SPI_STATUS);
          if (S3C_RX_FIFO_LVL(St) > 0u) break;
          KeStallExecutionProcessor(1);
        }
        if (S3C_RX_FIFO_LVL(St) == 0u) { TimedOut = TRUE; break; }
        LbRx[i] = (UCHAR)(Rd32(Spi21, S3C_SPI_RX_DATA) & 0xFFu);
      }
      Out->lb_status = St;
      if (!TimedOut) {
        Out->loopback_rx = (ULONG)LbRx[0] | ((ULONG)LbRx[1] << 8) |
                           ((ULONG)LbRx[2] << 16) | ((ULONG)LbRx[3] << 24);
        Out->loopback_ok = (LbRx[0] == 0xA5u && LbRx[1] == 0x5Au &&
                            LbRx[2] == 0x12u && LbRx[3] == 0x34u) ? 1u : 2u;
      }
      for (i = 0; i < 12u; i++) {
        Out->spi_regs[i] = (i == 7u) ? 0u : Rd32(Spi21, i * 4u);
      }
      Out->usi_ver = Rd32(Spi21, 0xC0u);
      Out->usi_con = Rd32(Spi21, 0xC4u);
      Out->usi_opt = Rd32(Spi21, 0xC8u);

      Wr32(Spi21, S3C_CS_REG, S3C_CS_SIG_INACT);
      Wr32(Spi21, S3C_CH_CFG, 0u);
      Wr32(Spi21, S3C_PACKET_CNT, 0u);
      MmUnmapIoSpace(Spi21, 0x1000);
      MmUnmapIoSpace(Cmu, 0x4000);
      return;
    }

    if (In->cs_mode == 14u || In->cs_mode == 17u) {
      /* Google runtime_resume USI sequence on SPI20: I2C -> USI_CON=0 -> SPI */
      if (Ext->UsiBase) {
        Wr32(Ext->UsiBase, ZUMA_USI_OFF, USI_SW_CONF_I2C);
        KeStallExecutionProcessor(10);
      }
      Wr32(Ext->SpiBase, USI_CON, 0u);
      KeStallExecutionProcessor(10);
      if (Ext->UsiBase) {
        Wr32(Ext->UsiBase, ZUMA_USI_OFF, USI_SW_CONF_SPI);
        KeStallExecutionProcessor(10);
      }
      Wr32(Ext->SpiBase, USI_OPTION, In->usi_opt);
      KeStallExecutionProcessor(10);
    }

    SpiFlushFifo(Ext);

    if (In->cs_mode == 15u || In->cs_mode == 17u) {
      Wr32(Ext->SpiBase, S3C_CLK_CFG, 0x00000103u);
    }

    if (In->cs_mode == 17u) {
      Mode |= (2u << 29) | (2u << 17);
      Wr32(Ext->SpiBase, S3C_MODE_CFG, Mode);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, 0u);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, 1u);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, S3C_PACKET_CNT_EN | 1u);
      Wr32(Ext->SpiBase, S3C_CS_REG, S3C_CS_SIG_INACT | S3C_CS_NSC_CNT_2 | S3C_CS_AUTO);
      Wr32(Ext->SpiBase, S3C_SPI_TX_DATA, 0x34125AA5u);
      Wr32(Ext->SpiBase, S3C_CH_CFG, S3C_CH_TX_ON | S3C_CH_RX_ON);

      St = 0u;
      for (Spin = 0; Spin < 5000u; Spin++) {
        St = Rd32(Ext->SpiBase, S3C_SPI_STATUS);
        if (S3C_RX_FIFO_LVL(St) > 0u) break;
        KeStallExecutionProcessor(1);
      }
      Out->lb_status = St;
      if (S3C_RX_FIFO_LVL(St) > 0u) {
        ULONG RxW = Rd32(Ext->SpiBase, S3C_SPI_RX_DATA);
        Out->loopback_rx = RxW;
        Out->loopback_ok = (RxW == 0x34125AA5u) ? 1u : 2u;
      }
    } else {
      Wr32(Ext->SpiBase, S3C_MODE_CFG, Mode);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, 0u);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, 4u);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, S3C_PACKET_CNT_EN | 4u);
      Wr32(Ext->SpiBase, S3C_CS_REG, S3C_CS_SIG_INACT | S3C_CS_NSC_CNT_2 | S3C_CS_AUTO);
      for (i = 0; i < 4u; i++) Wr32(Ext->SpiBase, S3C_SPI_TX_DATA, LbTx[i]);
      Wr32(Ext->SpiBase, S3C_CH_CFG, S3C_CH_TX_ON | S3C_CH_RX_ON);

      for (i = 0; i < 4u; i++) {
        St = 0u;
        for (Spin = 0; Spin < 5000u; Spin++) {
          St = Rd32(Ext->SpiBase, S3C_SPI_STATUS);
          if (S3C_RX_FIFO_LVL(St) > 0u) break;
          KeStallExecutionProcessor(1);
        }
        if (S3C_RX_FIFO_LVL(St) == 0u) { TimedOut = TRUE; break; }
        LbRx[i] = (UCHAR)(Rd32(Ext->SpiBase, S3C_SPI_RX_DATA) & 0xFFu);
      }
      Out->lb_status = St;
      if (!TimedOut) {
        Out->loopback_rx = (ULONG)LbRx[0] | ((ULONG)LbRx[1] << 8) |
                           ((ULONG)LbRx[2] << 16) | ((ULONG)LbRx[3] << 24);
        Out->loopback_ok = (LbRx[0] == 0xA5u && LbRx[1] == 0x5Au &&
                            LbRx[2] == 0x12u && LbRx[3] == 0x34u) ? 1u : 2u;
      }
    }

    for (i = 0; i < 12u; i++) {
      Out->spi_regs[i] = (i == 7u) ? 0u : Rd32(Ext->SpiBase, i * 4u);
    }
    Out->usi_ver = Rd32(Ext->SpiBase, 0xC0u);
    Out->usi_con = Rd32(Ext->SpiBase, 0xC4u);
    Out->usi_opt = Rd32(Ext->SpiBase, 0xC8u);

    if (In->cs_mode == 15u || In->cs_mode == 17u) {
      Wr32(Ext->SpiBase, S3C_CLK_CFG, 0u);
    }
    Wr32(Ext->SpiBase, S3C_CS_REG, S3C_CS_SIG_INACT);
    SpiFlushFifo(Ext);
    return;
  }

  if (In->cs_mode == 18u || In->cs_mode == 19u) {
    /* Decisive SPI12 (0x10CC0000, PERIC1) test: 18=no pinmux, 19=gpp21[4..7] fn=2 */
    PHYSICAL_ADDRESS CmuPa, SysPa, Spi12Pa;
    PUCHAR CmuP1, SysP1, Spi12;
    ULONG OrigCon = 0u;
    ULONG Loops;

    CmuPa.QuadPart = 0x10C00000ULL;
    SysPa.QuadPart = 0x10C21000ULL;
    Spi12Pa.QuadPart = 0x10CC0000ULL;
    CmuP1 = (PUCHAR)MmMapIoSpace(CmuPa, 0x4000, MmNonCached);
    SysP1 = (PUCHAR)MmMapIoSpace(SysPa, 0x1000, MmNonCached);
    Spi12 = (PUCHAR)MmMapIoSpace(Spi12Pa, 0x1000, MmNonCached);
    if (!CmuP1 || !SysP1 || !Spi12) {
      if (CmuP1) MmUnmapIoSpace(CmuP1, 0x4000);
      if (SysP1) MmUnmapIoSpace(SysP1, 0x1000);
      if (Spi12) MmUnmapIoSpace(Spi12, 0x1000);
      Out->loopback_ok = 0xEEu;
      return;
    }

    /* Ungate ONLY verified USI12_PERIC1 offsets from cmucal-sfr.c */
    Wr32(CmuP1, 0x2054u, 0u);   /* PCLK */
    Wr32(CmuP1, 0x2050u, 0u);   /* IPCLK */
    Wr32(CmuP1, 0x2098u, 0u);   /* RSTNSYNC */
    Wr32(CmuP1, 0x3044u, 0x6u); /* QCH, CLOCK_REQ=1 */
    Wr32(CmuP1, 0x0650u, 0u);   /* PLL_CON0_MUX_CLKCMU_PERIC1_USI12_USI_USER, MUX_SEL=0 */
    for (Spin = 0; Spin < 1000u; Spin++) {
      if ((Rd32(CmuP1, 0x0650u) & (1u << 16)) == 0u) break;
      KeStallExecutionProcessor(1);
    }
    Wr32(CmuP1, 0x1814u, 0u);   /* DIV = 0 */
    for (Spin = 0; Spin < 1000u; Spin++) {
      if ((Rd32(CmuP1, 0x1814u) & (1u << 16)) == 0u) break;
      KeStallExecutionProcessor(1);
    }
    KeStallExecutionProcessor(20);
    Out->cmu_mux      = Rd32(CmuP1, 0x0650u);
    Out->cmu_div      = Rd32(CmuP1, 0x1814u);
    Out->cmu_qch      = Rd32(CmuP1, 0x3044u);
    Out->cmu_ipclk    = Rd32(CmuP1, 0x2050u);
    Out->cmu_pclk     = Rd32(CmuP1, 0x2054u);
    Out->cmu_rstnsync = Rd32(CmuP1, 0x2098u);

    if (In->cs_mode == 19u && Ext->PinPBase) {
      OrigCon = Rd32(Ext->PinPBase, 0x40u);
      Wr32(Ext->PinPBase, 0x40u, (OrigCon & 0x0000FFFFu) | 0x22220000u);
      KeStallExecutionProcessor(10);
    }

    /* Select SPI mode on USI12_PERIC1 (SysP1 + 0x10) */
    Wr32(SysP1, 0x10u, USI_SW_CONF_I2C);
    KeStallExecutionProcessor(10);
    Wr32(Spi12, USI_CON, 0u);
    KeStallExecutionProcessor(10);
    Wr32(SysP1, 0x10u, USI_SW_CONF_SPI);
    KeStallExecutionProcessor(10);
    Wr32(Spi12, USI_OPTION, In->usi_opt);
    KeStallExecutionProcessor(10);

    /* Flush SPI12 */
    Wr32(Spi12, S3C_CH_CFG, S3C_CH_SW_RST);
    for (Loops = 0; Loops < 1000u; Loops++) {
      if (S3C_TX_FIFO_LVL(Rd32(Spi12, S3C_SPI_STATUS)) == 0u) break;
      KeStallExecutionProcessor(1);
    }
    Wr32(Spi12, S3C_CH_CFG, 0u);

    /* 4-byte self-loopback on SPI12 */
    Wr32(Spi12, S3C_MODE_CFG, S3C_MODE_TRAILCNT | S3C_MODE_LOOPBACK);
    Wr32(Spi12, S3C_PACKET_CNT, 0u);
    Wr32(Spi12, S3C_PACKET_CNT, 4u);
    Wr32(Spi12, S3C_PACKET_CNT, S3C_PACKET_CNT_EN | 4u);
    Wr32(Spi12, S3C_CS_REG, S3C_CS_SIG_INACT | S3C_CS_NSC_CNT_2 | S3C_CS_AUTO);
    for (i = 0; i < 4u; i++) Wr32(Spi12, S3C_SPI_TX_DATA, LbTx[i]);
    Wr32(Spi12, S3C_CH_CFG, S3C_CH_TX_ON | S3C_CH_RX_ON);

    for (i = 0; i < 4u; i++) {
      St = 0u;
      for (Spin = 0; Spin < 5000u; Spin++) {
        St = Rd32(Spi12, S3C_SPI_STATUS);
        if (S3C_RX_FIFO_LVL(St) > 0u) break;
        KeStallExecutionProcessor(1);
      }
      if (S3C_RX_FIFO_LVL(St) == 0u) { TimedOut = TRUE; break; }
      LbRx[i] = (UCHAR)(Rd32(Spi12, S3C_SPI_RX_DATA) & 0xFFu);
    }
    Out->lb_status = St;
    if (!TimedOut) {
      Out->loopback_rx = (ULONG)LbRx[0] | ((ULONG)LbRx[1] << 8) |
                         ((ULONG)LbRx[2] << 16) | ((ULONG)LbRx[3] << 24);
      Out->loopback_ok = (LbRx[0] == 0xA5u && LbRx[1] == 0x5Au &&
                          LbRx[2] == 0x12u && LbRx[3] == 0x34u) ? 1u : 2u;
    }
    for (i = 0; i < 12u; i++) {
      Out->spi_regs[i] = (i == 7u) ? 0u : Rd32(Spi12, i * 4u);
    }
    Out->usi_ver = Rd32(Spi12, 0xC0u);
    Out->usi_con = Rd32(Spi12, 0xC4u);
    Out->usi_opt = Rd32(Spi12, 0xC8u);

    Wr32(Spi12, S3C_CS_REG, S3C_CS_SIG_INACT);
    Wr32(Spi12, S3C_CH_CFG, 0u);
    Wr32(Spi12, S3C_PACKET_CNT, 0u);
    if (In->cs_mode == 19u && Ext->PinPBase) {
      Wr32(Ext->PinPBase, 0x40u, OrigCon);
    }
    MmUnmapIoSpace(Spi12, 0x1000);
    MmUnmapIoSpace(SysP1, 0x1000);
    MmUnmapIoSpace(CmuP1, 0x4000);
    return;
  }

  if (In->cs_mode >= 20u && In->cs_mode <= 23u) {
    if (In->cs_mode == 22u) {
      /* Writable bit probe of USI_OPTION, USI_CON, CS_REG, and CH_CFG across USI_OPTION 0..7 */
      static const ULONG Opts[6] = { 0u, 1u, 2u, 3u, 4u, 7u };
      Wr32(Ext->SpiBase, USI_OPTION, 0xFFu);
      Out->spi_regs[0] = Rd32(Ext->SpiBase, USI_OPTION);
      Wr32(Ext->SpiBase, USI_OPTION, 2u);
      Wr32(Ext->SpiBase, USI_CON, 0xFFu);
      Out->spi_regs[1] = Rd32(Ext->SpiBase, USI_CON);
      Wr32(Ext->SpiBase, USI_CON, 0u);
      for (i = 0; i < 6u; i++) {
        Wr32(Ext->SpiBase, USI_OPTION, Opts[i]);
        KeStallExecutionProcessor(5);
        Wr32(Ext->SpiBase, S3C_CH_CFG, 0u);
        Out->spi_regs[2u + i] = Rd32(Ext->SpiBase, S3C_CH_CFG);
      }
      Wr32(Ext->SpiBase, USI_OPTION, 2u);
      Wr32(Ext->SpiBase, S3C_CS_REG, 0xFFu);
      Out->spi_regs[8] = Rd32(Ext->SpiBase, S3C_CS_REG);
      Wr32(Ext->SpiBase, S3C_CS_REG, S3C_CS_SIG_INACT);
      if (Ext->UsiBase) {
        Wr32(Ext->SpiBase, USI_CON, 1u);
        Wr32(Ext->UsiBase, ZUMA_USI_OFF, 0u);
        KeStallExecutionProcessor(5);
        Out->spi_regs[9] = Rd32(Ext->SpiBase, S3C_CH_CFG);
        Wr32(Ext->UsiBase, ZUMA_USI_OFF, USI_SW_CONF_SPI);
        KeStallExecutionProcessor(5);
        Out->spi_regs[10] = Rd32(Ext->SpiBase, S3C_CH_CFG);
        Wr32(Ext->SpiBase, USI_CON, 0u);
        KeStallExecutionProcessor(5);
        Wr32(Ext->SpiBase, S3C_CH_CFG, 0u);
        Out->spi_regs[11] = Rd32(Ext->SpiBase, S3C_CH_CFG);
      }
      Out->usi_ver = Rd32(Ext->SpiBase, 0xC0u);
      Out->usi_con = Rd32(Ext->SpiBase, 0xC4u);
      Out->usi_opt = Rd32(Ext->SpiBase, 0xC8u);
      Out->loopback_ok = 99u;
      return;
    }

    if (In->cs_mode == 23u) {
      /* Measure exact ipclk frequency on USI2_HSI0 via UART loopback (UBRDIV=1 vs 100) */
      Wr32(Ext->SpiBase, USI_CON, 1u);
      KeStallExecutionProcessor(10);
      if (Ext->UsiBase) {
        Wr32(Ext->UsiBase, ZUMA_USI_OFF, 0x1u);
        KeStallExecutionProcessor(5);
      }
      Wr32(Ext->SpiBase, USI_CON, 0u);
      Wr32(Ext->SpiBase, USI_OPTION, 2u);
      KeStallExecutionProcessor(10);

      Wr32(Ext->SpiBase, 0x00u, 0x03u); /* ULCON 8N1 */
      Wr32(Ext->SpiBase, 0x08u, 0x06u); /* UFCON reset */
      Wr32(Ext->SpiBase, 0x2Cu, 0x00u); /* UFRACVAL */
      Wr32(Ext->SpiBase, 0x04u, 0x25u); /* UCON loopback */
      KeStallExecutionProcessor(5);

      /* Test 1: UBRDIV = 1 */
      Wr32(Ext->SpiBase, 0x28u, 1u);
      Wr32(Ext->SpiBase, 0x20u, 0x5Au);
      for (Spin = 0; Spin < 5000u; Spin++) {
        St = Rd32(Ext->SpiBase, 0x10u);
        if ((St & 1u) != 0u) break;
        KeStallExecutionProcessor(1);
      }
      Out->spi_regs[0] = Spin;
      Out->spi_regs[2] = (St & 1u) ? (Rd32(Ext->SpiBase, 0x24u) & 0xFFu) : 0xFFFFu;

      /* Test 2: UBRDIV = 100 */
      Wr32(Ext->SpiBase, 0x28u, 100u);
      Wr32(Ext->SpiBase, 0x20u, 0xA5u);
      for (Spin = 0; Spin < 20000u; Spin++) {
        St = Rd32(Ext->SpiBase, 0x10u);
        if ((St & 1u) != 0u) break;
        KeStallExecutionProcessor(1);
      }
      Out->spi_regs[1] = Spin;
      Out->spi_regs[3] = (St & 1u) ? (Rd32(Ext->SpiBase, 0x24u) & 0xFFu) : 0xFFFFu;
      Out->lb_status = St;
      Out->usi_ver = Rd32(Ext->SpiBase, 0xC0u);
      Out->usi_con = Rd32(Ext->SpiBase, 0xC4u);
      Out->usi_opt = Rd32(Ext->SpiBase, 0xC8u);

      /* Restore SPI mode */
      Wr32(Ext->SpiBase, USI_CON, 1u);
      KeStallExecutionProcessor(10);
      if (Ext->UsiBase) {
        Wr32(Ext->UsiBase, ZUMA_USI_OFF, USI_SW_CONF_SPI);
        KeStallExecutionProcessor(5);
      }
      Wr32(Ext->SpiBase, USI_CON, 0u);
      Wr32(Ext->SpiBase, USI_OPTION, 2u);
      Out->loopback_ok = (Out->spi_regs[2] == 0x5Au && Out->spi_regs[3] == 0xA5u) ? 1u : 0u;
      return;
    }

    SpiFlushFifo(Ext);
    if (In->cs_mode == 20u) {
      /* Enable CH_CFG + CS_REG FIRST, then push TX_DATA */
      Wr32(Ext->SpiBase, S3C_MODE_CFG, S3C_MODE_TRAILCNT | S3C_MODE_LOOPBACK);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, 0u);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, 4u);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, S3C_PACKET_CNT_EN | 4u);
      Wr32(Ext->SpiBase, S3C_CS_REG, 0u);
      Wr32(Ext->SpiBase, S3C_CH_CFG, S3C_CH_TX_ON | S3C_CH_RX_ON);
      for (i = 0; i < 4u; i++) Wr32(Ext->SpiBase, S3C_SPI_TX_DATA, LbTx[i]);
    } else {
      /* cs_mode == 21: Non-zero TX_RDY_LVL/RX_RDY_LVL + PACKET_CNT after CH_CFG */
      Wr32(Ext->SpiBase, S3C_MODE_CFG, S3C_MODE_TRAILCNT | (1u << 11) | (1u << 5) | S3C_MODE_LOOPBACK);
      Wr32(Ext->SpiBase, S3C_CS_REG, S3C_CS_SIG_INACT | S3C_CS_NSC_CNT_2 | S3C_CS_AUTO);
      for (i = 0; i < 4u; i++) Wr32(Ext->SpiBase, S3C_SPI_TX_DATA, LbTx[i]);
      Wr32(Ext->SpiBase, S3C_CH_CFG, S3C_CH_TX_ON | S3C_CH_RX_ON);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, 0u);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, 4u);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, S3C_PACKET_CNT_EN | 4u);
    }

    for (i = 0; i < 4u; i++) {
      St = 0u;
      for (Spin = 0; Spin < 5000u; Spin++) {
        St = Rd32(Ext->SpiBase, S3C_SPI_STATUS);
        if (S3C_RX_FIFO_LVL(St) > 0u) break;
        KeStallExecutionProcessor(1);
      }
      if (S3C_RX_FIFO_LVL(St) == 0u) { TimedOut = TRUE; break; }
      LbRx[i] = (UCHAR)(Rd32(Ext->SpiBase, S3C_SPI_RX_DATA) & 0xFFu);
    }
    Out->lb_status = St;
    if (!TimedOut) {
      Out->loopback_rx = (ULONG)LbRx[0] | ((ULONG)LbRx[1] << 8) |
                         ((ULONG)LbRx[2] << 16) | ((ULONG)LbRx[3] << 24);
      Out->loopback_ok = (LbRx[0] == 0xA5u && LbRx[1] == 0x5Au &&
                          LbRx[2] == 0x12u && LbRx[3] == 0x34u) ? 1u : 2u;
    }
    for (i = 0; i < 12u; i++) {
      Out->spi_regs[i] = (i == 7u) ? 0u : Rd32(Ext->SpiBase, i * 4u);
    }
    Out->usi_ver = Rd32(Ext->SpiBase, 0xC0u);
    Out->usi_con = Rd32(Ext->SpiBase, 0xC4u);
    Out->usi_opt = Rd32(Ext->SpiBase, 0xC8u);
    Wr32(Ext->SpiBase, S3C_CS_REG, S3C_CS_SIG_INACT);
    SpiFlushFifo(Ext);
    return;
  }

  SpiFlushFifo(Ext);
  Wr32(Ext->SpiBase, S3C_MODE_CFG,
       S3C_MODE_TRAILCNT | ((In->cs_mode == 3u) ? 0u : S3C_MODE_LOOPBACK));

  if (In->cs_mode == 4u || In->cs_mode == 6u) {
    Wr32(Ext->SpiBase, S3C_PACKET_CNT, 0u);
  } else {
    Wr32(Ext->SpiBase, S3C_PACKET_CNT, 0u);
    Wr32(Ext->SpiBase, S3C_PACKET_CNT, 4u);
    Wr32(Ext->SpiBase, S3C_PACKET_CNT, S3C_PACKET_CNT_EN | 4u);
  }
  Wr32(Ext->SpiBase, S3C_PENDING_CLR, 0x1Eu);
  Wr32(Ext->SpiBase, S3C_PENDING_CLR, 0u);

  if (In->cs_mode == 1u || In->cs_mode == 3u || In->cs_mode == 5u) {
    Wr32(Ext->SpiBase, S3C_CS_REG, S3C_CS_SIG_INACT | S3C_CS_NSC_CNT_2 | S3C_CS_AUTO);
  }

  for (i = 0; i < 4u; i++) {
    Wr32(Ext->SpiBase, S3C_SPI_TX_DATA, LbTx[i]);
  }

  if (In->cs_mode == 5u) {
    Wr32(Ext->SpiBase, S3C_CH_CFG, S3C_CH_HS_EN | S3C_CH_TX_ON | S3C_CH_RX_ON);
  } else if (In->cs_mode == 6u) {
    Wr32(Ext->SpiBase, S3C_CH_CFG, S3C_CH_TX_ON);
  } else {
    Wr32(Ext->SpiBase, S3C_CH_CFG, S3C_CH_TX_ON | S3C_CH_RX_ON);
  }

  if (In->cs_mode == 0u || In->cs_mode == 4u || In->cs_mode == 6u) {
    Wr32(Ext->SpiBase, S3C_CS_REG, 0u);
  } else if (In->cs_mode == 2u) {
    Wr32(Ext->SpiBase, S3C_CS_REG, S3C_CS_SIG_INACT | S3C_CS_NSC_CNT_2 | S3C_CS_AUTO);
  }

  if (In->cs_mode == 6u) {
    St = 0u;
    for (Spin = 0; Spin < 5000u; Spin++) {
      St = Rd32(Ext->SpiBase, S3C_SPI_STATUS);
      if (S3C_TX_FIFO_LVL(St) == 0u) break;
      KeStallExecutionProcessor(1);
    }
    TimedOut = (S3C_TX_FIFO_LVL(St) != 0u);
  } else {
    for (i = 0; i < 4u; i++) {
      St = 0u;
      for (Spin = 0; Spin < 5000u; Spin++) {
        St = Rd32(Ext->SpiBase, S3C_SPI_STATUS);
        if (S3C_RX_FIFO_LVL(St) > 0u) break;
        KeStallExecutionProcessor(1);
      }
      if (S3C_RX_FIFO_LVL(St) == 0u) {
        TimedOut = TRUE;
        break;
      }
      LbRx[i] = (UCHAR)(Rd32(Ext->SpiBase, S3C_SPI_RX_DATA) & 0xFFu);
    }
  }

  Out->lb_status = St;
  for (i = 0; i < 12u; i++) {
    if (i == 7u) {
      Out->spi_regs[i] = 0u; /* skip 0x1C RX_DATA to avoid popping FIFO */
    } else {
      Out->spi_regs[i] = Rd32(Ext->SpiBase, i * 4u);
    }
  }
  Out->usi_ver = Rd32(Ext->SpiBase, 0xC0u);
  Out->usi_con = Rd32(Ext->SpiBase, 0xC4u);
  Out->usi_opt = Rd32(Ext->SpiBase, 0xC8u);

  Wr32(Ext->SpiBase, S3C_CS_REG, S3C_CS_SIG_INACT);
  SpiFlushFifo(Ext);

  if (TimedOut) {
    Out->loopback_ok = 0u;
  } else if (In->cs_mode == 6u) {
    Out->loopback_ok = 1u;
  } else {
    Out->loopback_rx = (ULONG)LbRx[0] | ((ULONG)LbRx[1] << 8) |
                       ((ULONG)LbRx[2] << 16) | ((ULONG)LbRx[3] << 24);
    Out->loopback_ok = (LbRx[0] == 0xA5u && LbRx[1] == 0x5Au &&
                        LbRx[2] == 0x12u && LbRx[3] == 0x34u) ? 1u : 2u;
  }

  if (In->do_goodix && Out->loopback_ok == 1u) {
    if (GoodixRead(Ext, GOODIX_FW_VER_ADDR_D, Out->goodix_fw, sizeof(Out->goodix_fw))) {
      Out->goodix_ok = IsDummyData(Out->goodix_fw, sizeof(Out->goodix_fw)) ? 2u : 1u;
    }
  }
}

static VOID AcpmInitAndProbe(ZUMA_TOUCH_EXT *Ext) {
  ULONG ChansOff, NumChans, i;
  ULONG Ch2Desc = 0;
  ULONG R0 = 0, R1 = 0;
  BOOLEAN TurnedOn = FALSE;

  if (!Ext->MboxBase || !Ext->SramBase) return;

  ChansOff = Rd32(Ext->SramBase, ZUMA_ACPM_INIT_OFF + 0x08u);
  NumChans = Rd32(Ext->SramBase, ZUMA_ACPM_INIT_OFF + 0x18u);
  Ext->Status.acpm_chans_off = ChansOff;
  Ext->Status.acpm_num_chans = NumChans;

  if (ChansOff == 0 || ChansOff >= 0x50000u || NumChans == 0 || NumChans > 32u) {
    Ext->Status.acpm_pmic_ok = 3u;
    return;
  }

  for (i = 0; i < NumChans; i++) {
    ULONG Off = ChansOff + i * 0x48u;
    if (Off + 0x48u > ZUMA_ACPM_SRAM_SIZE) break;
    ULONG Id   = Rd32(Ext->SramBase, Off + 0x00u);
    ULONG Qlen = Rd32(Ext->SramBase, Off + 0x34u);
    ULONG Mlen = Rd32(Ext->SramBase, Off + 0x38u);
    if (Id == 0u) {
      Ext->Status.acpm_ch0_info = ((Qlen & 0xFFFFu) << 16) | (Mlen & 0xFFFFu);
    } else if (Id == 2u) {
      Ch2Desc = Off;
      Ext->Status.acpm_ch2_qlen = Qlen;
      Ext->Status.acpm_ch2_mlen = Mlen;
    }
  }

  if (Ch2Desc == 0) {
    Ext->Status.acpm_pmic_ok = 3u;
    return;
  }

  if (AcpmPmicXfer(Ext, Ch2Desc, 0u, 0x00u, 0u, 0u, &R0, &R1)) {
    Ext->Status.acpm_pmic_ok = 1u;
    Ext->Status.acpm_pmic_rxd0 = R0;
    Ext->Status.acpm_pmic_rxd1 = R1;
  } else {
    Ext->Status.acpm_pmic_ok = 2u;
    return;
  }

  /* Enable S2MPG14 LDO4M (AVDD 3.3V) and LDO25M (VDD 1.8V) if not already ON */
  EnableLdoIfOff(Ext, Ch2Desc, 0x2Eu, &Ext->Status.ldo4_before_after, &TurnedOn);
  EnableLdoIfOff(Ext, Ch2Desc, 0x43u, &Ext->Status.ldo25_before_after, &TurnedOn);
  if (TurnedOn) {
    LARGE_INTEGER Delay;
    Delay.QuadPart = -2000000LL; /* 200 ms rail settle for cold LDO power-on */
    KeDelayExecutionThread(KernelMode, FALSE, &Delay);
  }
}

static VOID StartHardware(ZUMA_TOUCH_EXT *Ext) {
  PHYSICAL_ADDRESS Pa;

  Ext->Status.magic = ZUMA_TOUCH_MAGIC;
  Ext->Status.probe_stage = ZUMA_TOUCH_STAGE_INIT;

  Pa.QuadPart = ZUMA_SPI20_PA;
  Ext->SpiBase = (PUCHAR)MmMapIoSpace(Pa, 0x1000, MmNonCached);
  Pa.QuadPart = ZUMA_USI_PAGE_PA;
  Ext->UsiBase = (PUCHAR)MmMapIoSpace(Pa, 0x1000, MmNonCached);
  Pa.QuadPart = ZUMA_PINCTRL_N_PA;
  Ext->PinNBase = (PUCHAR)MmMapIoSpace(Pa, 0x1000, MmNonCached);
  Pa.QuadPart = ZUMA_PINCTRL_P_PA;
  Ext->PinPBase = (PUCHAR)MmMapIoSpace(Pa, 0x1000, MmNonCached);
  Pa.QuadPart = ZUMA_ACPM_MBOX_PA;
  Ext->MboxBase = (PUCHAR)MmMapIoSpace(Pa, 0x1000, MmNonCached);
  Pa.QuadPart = ZUMA_ACPM_SRAM_PA;
  Ext->SramBase = (PUCHAR)MmMapIoSpace(Pa, ZUMA_ACPM_SRAM_SIZE, MmNonCached);

  if (!Ext->SpiBase) return;
  Ext->Status.probe_stage = ZUMA_TOUCH_STAGE_MAPPED;

  AcpmInitAndProbe(Ext);

  if (Ext->UsiBase) {
    Ext->Status.usi_con = Rd32(Ext->UsiBase, ZUMA_USI_OFF);
    Wr32(Ext->UsiBase, ZUMA_USI_OFF, USI_SW_CONF_SPI);
    KeStallExecutionProcessor(10);
    Ext->Status.usi_con_after = Rd32(Ext->UsiBase, ZUMA_USI_OFF);
  }
  if (Ext->PinNBase) {
    Ext->Status.gpn0_con = Rd32(Ext->PinNBase, 0x00);
    Ext->Status.gpn0_dat = Rd32(Ext->PinNBase, 0x04);
  }
  if (Ext->PinPBase) {
    /* gpp19=0x00, gpp20=0x20, gpp21=0x40 */
    ULONG Con = Rd32(Ext->PinPBase, 0x40);
    ULONG Dat = Rd32(Ext->PinPBase, 0x44);
    Ext->Status.gpp21_con = Con;
    Ext->Status.gpp21_dat = Dat;
    /* Ensure ts_reset (gpp21[2]) is configured as output HIGH */
    Con = (Con & ~(0xFu << 8)) | (0x1u << 8);
    Wr32(Ext->PinPBase, 0x40, Con);
    Wr32(Ext->PinPBase, 0x44, Dat | (1u << 2));
  }

  EnableUsi2Clocks(Ext);
  if (!SpiInit(Ext)) return;

  /* Internal SPI self-loopback test (proves ipclk_spi is running) */
  {
    const UCHAR LbTx[4] = { 0xA5u, 0x5Au, 0x12u, 0x34u };
    UCHAR LbRx[4] = { 0, 0, 0, 0 };
    if (SpiTransferEx(Ext, LbTx, LbRx, 4, TRUE)) {
      Ext->Status.loopback_rx = (ULONG)LbRx[0] | ((ULONG)LbRx[1] << 8) |
                                ((ULONG)LbRx[2] << 16) | ((ULONG)LbRx[3] << 24);
      Ext->Status.loopback_ok = (LbRx[0] == 0xA5u && LbRx[1] == 0x5Au &&
                                 LbRx[2] == 0x12u && LbRx[3] == 0x34u) ? 1u : 2u;
    } else {
      Ext->Status.loopback_ok = 0u;
    }
  }

  GoodixProbe(Ext);

  if (Ext->Status.probe_stage < ZUMA_TOUCH_STAGE_IC_INFO_OK && Ext->PinPBase) {
    /* Pulse ts_reset (gpp21[2]) LOW 15 ms, then HIGH 150 ms, and retry GoodixProbe.
       Retry even when FW read succeeded (stage=FW_OK) but ic_info failed on cold boot. */
    LARGE_INTEGER Delay;
    ULONG Dat = Rd32(Ext->PinPBase, 0x44);
    int Attempt;
    for (Attempt = 0; Attempt < 2 && Ext->Status.probe_stage < ZUMA_TOUCH_STAGE_IC_INFO_OK; Attempt++) {
      Wr32(Ext->PinPBase, 0x44, Dat & ~(1u << 2));
      Delay.QuadPart = -150000LL; /* 15 ms */
      KeDelayExecutionThread(KernelMode, FALSE, &Delay);
      Wr32(Ext->PinPBase, 0x44, Dat | (1u << 2));
      Delay.QuadPart = -1500000LL; /* 150 ms */
      KeDelayExecutionThread(KernelMode, FALSE, &Delay);
      Ext->Status.gpp21_con = Rd32(Ext->PinPBase, 0x40);
      Ext->Status.gpp21_dat = Rd32(Ext->PinPBase, 0x44);
      GoodixProbe(Ext);
    }
  }

  if (Ext->Status.touch_data_addr != 0 && Ext->VhfHandle) {
    NTSTATUS St = VhfStart(Ext->VhfHandle);
    Ext->Status.vhf_status = (uint32_t)St;
    if (NT_SUCCESS(St)) {
      HANDLE Th = NULL;
      Ext->VhfStarted = TRUE;
      Ext->Stopping = FALSE;
      KeInitializeEvent(&Ext->StopEvent, NotificationEvent, FALSE);
      St = PsCreateSystemThread(&Th, THREAD_ALL_ACCESS, NULL, NULL, NULL, TouchPollThread, Ext);
      if (NT_SUCCESS(St)) {
        ObReferenceObjectByHandle(Th, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                                  (PVOID *)&Ext->PollThread, NULL);
        ZwClose(Th);
        Ext->Status.probe_stage = ZUMA_TOUCH_STAGE_VHF_RUN;
      }
    }
  }
}

static VOID StopHardware(ZUMA_TOUCH_EXT *Ext) {
  if (Ext->PollThread) {
    Ext->Stopping = TRUE;
    KeSetEvent(&Ext->StopEvent, IO_NO_INCREMENT, FALSE);
    KeWaitForSingleObject(Ext->PollThread, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject(Ext->PollThread);
    Ext->PollThread = NULL;
  }
  if (Ext->VhfHandle) {
    VhfDelete(Ext->VhfHandle, TRUE);
    Ext->VhfHandle = NULL;
    Ext->VhfStarted = FALSE;
  }
  if (Ext->SpiBase)  { MmUnmapIoSpace(Ext->SpiBase, 0x1000);  Ext->SpiBase = NULL; }
  if (Ext->UsiBase)  { MmUnmapIoSpace(Ext->UsiBase, 0x1000);  Ext->UsiBase = NULL; }
  if (Ext->PinNBase) { MmUnmapIoSpace(Ext->PinNBase, 0x1000); Ext->PinNBase = NULL; }
  if (Ext->PinPBase) { MmUnmapIoSpace(Ext->PinPBase, 0x1000); Ext->PinPBase = NULL; }
  if (Ext->MboxBase) { MmUnmapIoSpace(Ext->MboxBase, 0x1000); Ext->MboxBase = NULL; }
  if (Ext->SramBase) { MmUnmapIoSpace(Ext->SramBase, ZUMA_ACPM_SRAM_SIZE); Ext->SramBase = NULL; }
}

static NTSTATUS SyncCompletion(PDEVICE_OBJECT Dev, PIRP Irp, PVOID Ctx) {
  UNREFERENCED_PARAMETER(Dev);
  UNREFERENCED_PARAMETER(Irp);
  KeSetEvent((PKEVENT)Ctx, IO_NO_INCREMENT, FALSE);
  return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS SendIrpSync(PDEVICE_OBJECT Lower, PIRP Irp) {
  KEVENT Evt;
  NTSTATUS St;
  KeInitializeEvent(&Evt, NotificationEvent, FALSE);
  IoCopyCurrentIrpStackLocationToNext(Irp);
  IoSetCompletionRoutine(Irp, SyncCompletion, &Evt, TRUE, TRUE, TRUE);
  St = IoCallDriver(Lower, Irp);
  if (St == STATUS_PENDING) {
    KeWaitForSingleObject(&Evt, Executive, KernelMode, FALSE, NULL);
    St = Irp->IoStatus.Status;
  }
  return St;
}

static NTSTATUS DispatchPnp(PDEVICE_OBJECT Dev, PIRP Irp) {
  ZUMA_TOUCH_EXT *Ext = (ZUMA_TOUCH_EXT *)Dev->DeviceExtension;
  PIO_STACK_LOCATION Sp = IoGetCurrentIrpStackLocation(Irp);
  NTSTATUS St;

  switch (Sp->MinorFunction) {
  case IRP_MN_START_DEVICE:
    St = SendIrpSync(Ext->Lower, Irp);
    if (NT_SUCCESS(St)) {
      StartHardware(Ext);
    }
    Irp->IoStatus.Status = St;
    IoCompleteRequest(Irp, IO_NO_INCREMENT);
    return St;

  case IRP_MN_QUERY_REMOVE_DEVICE:
  case IRP_MN_CANCEL_REMOVE_DEVICE:
    Irp->IoStatus.Status = STATUS_SUCCESS;
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(Ext->Lower, Irp);

  case IRP_MN_SURPRISE_REMOVAL:
    StopHardware(Ext);
    Irp->IoStatus.Status = STATUS_SUCCESS;
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(Ext->Lower, Irp);

  case IRP_MN_REMOVE_DEVICE:
    StopHardware(Ext);
    if (Ext->SymLinkCreated) {
      IoDeleteSymbolicLink(&Ext->SymLink);
      Ext->SymLinkCreated = FALSE;
    }
    IoSkipCurrentIrpStackLocation(Irp);
    St = IoCallDriver(Ext->Lower, Irp);
    IoDetachDevice(Ext->Lower);
    IoDeleteDevice(Dev);
    return St;

  default:
    IoSkipCurrentIrpStackLocation(Irp);
    return IoCallDriver(Ext->Lower, Irp);
  }
}

static NTSTATUS DispatchPower(PDEVICE_OBJECT Dev, PIRP Irp) {
  ZUMA_TOUCH_EXT *Ext = (ZUMA_TOUCH_EXT *)Dev->DeviceExtension;
  PoStartNextPowerIrp(Irp);
  IoSkipCurrentIrpStackLocation(Irp);
  return PoCallDriver(Ext->Lower, Irp);
}

static NTSTATUS DispatchCreateClose(PDEVICE_OBJECT Dev, PIRP Irp) {
  UNREFERENCED_PARAMETER(Dev);
  Irp->IoStatus.Status = STATUS_SUCCESS;
  Irp->IoStatus.Information = 0;
  IoCompleteRequest(Irp, IO_NO_INCREMENT);
  return STATUS_SUCCESS;
}

static NTSTATUS DispatchDeviceControl(PDEVICE_OBJECT Dev, PIRP Irp) {
  ZUMA_TOUCH_EXT *Ext = (ZUMA_TOUCH_EXT *)Dev->DeviceExtension;
  PIO_STACK_LOCATION Sp = IoGetCurrentIrpStackLocation(Irp);
  NTSTATUS St = STATUS_INVALID_DEVICE_REQUEST;
  ULONG_PTR Info = 0;

  if (Sp->Parameters.DeviceIoControl.IoControlCode == IOCTL_ZUMATOUCH_GET_STATUS) {
    if (Sp->Parameters.DeviceIoControl.OutputBufferLength >= sizeof(ZUMA_TOUCH_STATUS) &&
        Irp->AssociatedIrp.SystemBuffer != NULL) {
      RtlCopyMemory(Irp->AssociatedIrp.SystemBuffer, &Ext->Status, sizeof(ZUMA_TOUCH_STATUS));
      St = STATUS_SUCCESS;
      Info = sizeof(ZUMA_TOUCH_STATUS);
    } else {
      St = STATUS_BUFFER_TOO_SMALL;
    }
  } else if (Sp->Parameters.DeviceIoControl.IoControlCode == IOCTL_ZUMATOUCH_SPI_TEST) {
    if (!Ext->SpiBase) {
      St = STATUS_DEVICE_NOT_READY;
    } else if (Sp->Parameters.DeviceIoControl.InputBufferLength >= sizeof(ZUMA_SPI_TEST_IN) &&
               Sp->Parameters.DeviceIoControl.OutputBufferLength >= sizeof(ZUMA_SPI_TEST_OUT) &&
               Irp->AssociatedIrp.SystemBuffer != NULL) {
      ZUMA_SPI_TEST_IN TestIn;
      RtlCopyMemory(&TestIn, Irp->AssociatedIrp.SystemBuffer, sizeof(TestIn));
      RunSpiTest(Ext, &TestIn, (ZUMA_SPI_TEST_OUT *)Irp->AssociatedIrp.SystemBuffer);
      St = STATUS_SUCCESS;
      Info = sizeof(ZUMA_SPI_TEST_OUT);
    } else {
      St = STATUS_BUFFER_TOO_SMALL;
    }
  } else if (Sp->Parameters.DeviceIoControl.IoControlCode == IOCTL_ZUMATOUCH_DUMP_SPI) {
    if (!Ext->SpiBase) {
      St = STATUS_DEVICE_NOT_READY;
    } else if (Sp->Parameters.DeviceIoControl.OutputBufferLength >= 64u * sizeof(ULONG) &&
               Irp->AssociatedIrp.SystemBuffer != NULL) {
      ULONG *Out = (ULONG *)Irp->AssociatedIrp.SystemBuffer;
      ULONG idx;
      const UCHAR LbTx[4] = { 0xA5u, 0x5Au, 0x12u, 0x34u };
      RtlZeroMemory(Out, 64u * sizeof(ULONG));
      /* Verified-safe offsets ONLY: SPI 0x00..0x2C, USI 0xC0..0xC8, SYSREG 0x1102101C */
      for (idx = 0; idx < 12u; idx++) {
        Out[idx] = (idx == 7u) ? 0u : Rd32(Ext->SpiBase, idx * 4u);
      }
      Out[16] = Rd32(Ext->SpiBase, 0xC0u);
      Out[17] = Rd32(Ext->SpiBase, 0xC4u);
      Out[18] = Rd32(Ext->SpiBase, 0xC8u);
      Out[28] = Ext->UsiBase ? Rd32(Ext->UsiBase, ZUMA_USI_OFF) : 0u;
      /* CH_CFG bit-writability probe */
      Wr32(Ext->SpiBase, USI_CON, 1u);
      KeStallExecutionProcessor(10);
      Out[44] = Rd32(Ext->SpiBase, S3C_CH_CFG);
      Wr32(Ext->SpiBase, USI_CON, 0u);
      KeStallExecutionProcessor(10);
      Out[45] = Rd32(Ext->SpiBase, S3C_CH_CFG);
      Wr32(Ext->SpiBase, S3C_CH_CFG, 0x00u);
      Out[46] = Rd32(Ext->SpiBase, S3C_CH_CFG);
      Wr32(Ext->SpiBase, S3C_CH_CFG, 0x10u);
      Out[47] = Rd32(Ext->SpiBase, S3C_CH_CFG);
      Wr32(Ext->SpiBase, S3C_CH_CFG, 0x0Cu);
      Out[48] = Rd32(Ext->SpiBase, S3C_CH_CFG);
      Wr32(Ext->SpiBase, S3C_CH_CFG, 0x40u);
      Out[49] = Rd32(Ext->SpiBase, S3C_CH_CFG);
      Wr32(Ext->SpiBase, S3C_CH_CFG, 0xCFu);
      Out[50] = Rd32(Ext->SpiBase, S3C_CH_CFG);
      Wr32(Ext->SpiBase, S3C_CH_CFG, 0x00u);
      Out[51] = Rd32(Ext->SpiBase, S3C_CH_CFG);
      /* Step-by-step TX FIFO level probe (4 bytes in loopback) */
      SpiFlushFifo(Ext);
      Wr32(Ext->SpiBase, S3C_MODE_CFG, S3C_MODE_TRAILCNT | S3C_MODE_LOOPBACK);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, 0u);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, 4u);
      Wr32(Ext->SpiBase, S3C_PACKET_CNT, S3C_PACKET_CNT_EN | 4u);
      for (idx = 0; idx < 4u; idx++) {
        Wr32(Ext->SpiBase, S3C_SPI_TX_DATA, LbTx[idx]);
      }
      Out[52] = Rd32(Ext->SpiBase, S3C_SPI_STATUS);
      Wr32(Ext->SpiBase, S3C_CH_CFG, S3C_CH_TX_ON | S3C_CH_RX_ON);
      KeStallExecutionProcessor(5);
      Out[53] = Rd32(Ext->SpiBase, S3C_SPI_STATUS);
      Wr32(Ext->SpiBase, S3C_CS_REG, 0u);
      KeStallExecutionProcessor(50);
      Out[54] = Rd32(Ext->SpiBase, S3C_SPI_STATUS);
      Wr32(Ext->SpiBase, S3C_CS_REG, S3C_CS_SIG_INACT);
      SpiFlushFifo(Ext);
      St = STATUS_SUCCESS;
      Info = 64u * sizeof(ULONG);
    } else {
      St = STATUS_BUFFER_TOO_SMALL;
    }
  } else if (Sp->Parameters.DeviceIoControl.IoControlCode == IOCTL_ZUMATOUCH_DUMP_ACPM) {
    ULONG BaseOff = Ext->Status.acpm_chans_off;
    if (!Ext->SramBase || BaseOff == 0 || BaseOff + 64u * sizeof(ULONG) > ZUMA_ACPM_SRAM_SIZE) {
      St = STATUS_DEVICE_NOT_READY;
    } else if (Sp->Parameters.DeviceIoControl.OutputBufferLength >= 64u * sizeof(ULONG) &&
               Irp->AssociatedIrp.SystemBuffer != NULL) {
      ULONG *Out = (ULONG *)Irp->AssociatedIrp.SystemBuffer;
      ULONG idx;
      for (idx = 0; idx < 64u; idx++) {
        Out[idx] = Rd32(Ext->SramBase, BaseOff + idx * 4u);
      }
      St = STATUS_SUCCESS;
      Info = 64u * sizeof(ULONG);
    } else {
      St = STATUS_BUFFER_TOO_SMALL;
    }
  }

  Irp->IoStatus.Status = St;
  Irp->IoStatus.Information = Info;
  IoCompleteRequest(Irp, IO_NO_INCREMENT);
  return St;
}

static NTSTATUS AddDevice(PDRIVER_OBJECT Driver, PDEVICE_OBJECT Pdo) {
  UNICODE_STRING DevName, SymName;
  PDEVICE_OBJECT Fdo = NULL;
  ZUMA_TOUCH_EXT *Ext;
  VHF_CONFIG VhfCfg;
  NTSTATUS St;

  RtlInitUnicodeString(&DevName, L"\\Device\\ZumaTouch");
  St = IoCreateDevice(Driver, sizeof(ZUMA_TOUCH_EXT), &DevName,
                      FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE, &Fdo);
  if (!NT_SUCCESS(St)) return St;

  Ext = (ZUMA_TOUCH_EXT *)Fdo->DeviceExtension;
  RtlZeroMemory(Ext, sizeof(*Ext));
  Ext->Self = Fdo;
  Ext->Status.magic = ZUMA_TOUCH_MAGIC;

  Ext->Lower = IoAttachDeviceToDeviceStack(Fdo, Pdo);
  if (!Ext->Lower) {
    IoDeleteDevice(Fdo);
    return STATUS_NO_SUCH_DEVICE;
  }

  RtlInitUnicodeString(&SymName, L"\\DosDevices\\ZumaTouch");
  Ext->SymLink = SymName;
  if (NT_SUCCESS(IoCreateSymbolicLink(&SymName, &DevName))) {
    Ext->SymLinkCreated = TRUE;
  }

  VHF_CONFIG_INIT(&VhfCfg, Fdo, sizeof(g_HidReportDescriptor), g_HidReportDescriptor);
  VhfCfg.VhfClientContext = Ext;
  VhfCfg.VendorID = 0x27C6;  /* Goodix */
  VhfCfg.ProductID = 0x7901; /* Berlin-D */
  VhfCfg.VersionNumber = 0x0100;
  VhfCfg.EvtVhfAsyncOperationGetFeature = TouchEvtGetFeature;

  St = VhfCreate(&VhfCfg, &Ext->VhfHandle);
  Ext->Status.vhf_status = (uint32_t)St;
  if (!NT_SUCCESS(St)) {
    /* Non-fatal in Stage T1 so probe IOCTL still works */
    Ext->VhfHandle = NULL;
  }

  Fdo->Flags |= DO_BUFFERED_IO | DO_POWER_PAGABLE;
  Fdo->Flags &= ~DO_DEVICE_INITIALIZING;
  return STATUS_SUCCESS;
}

static VOID DriverUnload(PDRIVER_OBJECT Driver) {
  UNREFERENCED_PARAMETER(Driver);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT Driver, PUNICODE_STRING RegPath) {
  UNREFERENCED_PARAMETER(RegPath);
  Driver->DriverExtension->AddDevice = AddDevice;
  Driver->DriverUnload = DriverUnload;
  Driver->MajorFunction[IRP_MJ_PNP] = DispatchPnp;
  Driver->MajorFunction[IRP_MJ_POWER] = DispatchPower;
  Driver->MajorFunction[IRP_MJ_CREATE] = DispatchCreateClose;
  Driver->MajorFunction[IRP_MJ_CLOSE] = DispatchCreateClose;
  Driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = DispatchDeviceControl;
  return STATUS_SUCCESS;
}
