#pragma once

#ifndef _KERNEL_MODE
#include <stdint.h>
#include <windows.h>
#include <winioctl.h>
#else
#include <ntddk.h>
typedef unsigned char  uint8_t;
typedef unsigned short uint16_t;
typedef unsigned int   uint32_t;
typedef unsigned long long uint64_t;
#endif

#define ZUMA_TOUCH_MAGIC 0x544D555Au /* 'ZUMT' */

#define IOCTL_ZUMATOUCH_GET_STATUS \
  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_ZUMATOUCH_DUMP_ACPM \
  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x803, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_ZUMATOUCH_SPI_TEST \
  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x804, METHOD_BUFFERED, FILE_ANY_ACCESS)
#define IOCTL_ZUMATOUCH_DUMP_SPI \
  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x805, METHOD_BUFFERED, FILE_ANY_ACCESS)

typedef enum _ZUMA_TOUCH_STAGE {
  ZUMA_TOUCH_STAGE_INIT       = 0,
  ZUMA_TOUCH_STAGE_MAPPED     = 1,
  ZUMA_TOUCH_STAGE_SPI_OK     = 2,
  ZUMA_TOUCH_STAGE_FW_OK      = 3,
  ZUMA_TOUCH_STAGE_IC_INFO_OK = 4,
  ZUMA_TOUCH_STAGE_VHF_RUN    = 5,
} ZUMA_TOUCH_STAGE;

#pragma pack(push, 1)
typedef struct _ZUMA_TOUCH_STATUS {
  uint32_t magic;
  uint32_t probe_stage;

  uint32_t usi_con;
  uint32_t spi_ch_cfg;
  uint32_t spi_mode_cfg;
  uint32_t spi_status;
  uint32_t spi_cs_reg;

  uint32_t gpn0_con;
  uint32_t gpn0_dat;
  uint32_t gpp21_con;
  uint32_t gpp21_dat;

  uint8_t  fw_raw[28];
  uint16_t ic_info_len;
  uint16_t reserved0;
  uint32_t touch_data_addr;

  uint32_t vhf_status;
  uint32_t poll_count;
  uint32_t touch_events;
  uint32_t spi_errors;

  uint16_t last_x;
  uint16_t last_y;
  uint8_t  last_count;
  uint8_t  last_status;
  uint16_t reserved1;

  uint32_t usi_con_after;
  uint32_t usi_ip_con;
  uint32_t usi_ip_opt;
  uint32_t spi_ch_cfg_after;

  uint32_t loopback_ok;
  uint32_t loopback_rx;

  uint32_t acpm_chans_off;
  uint32_t acpm_num_chans;
  uint32_t acpm_ch2_qlen;
  uint32_t acpm_ch2_mlen;
  uint32_t acpm_pmic_ok;
  uint32_t acpm_pmic_rxd0;
  uint32_t acpm_pmic_rxd1;
  uint32_t acpm_ch0_info;

  uint32_t ldo4_before_after;
  uint32_t ldo25_before_after;
  uint32_t cmu_ipclk_after;
  uint32_t cmu_gate_after;

  uint32_t cmu_mux_after;
  uint32_t cmu_div_after;
  uint32_t cmu_qch_after;
  uint32_t cmu_peri_user;
  uint32_t cmu_ctrl_opt;
  uint32_t spi_ch_cfg_xfer;
  uint32_t spi_mode_cfg_xfer;
  uint32_t spi_pkt_cnt_xfer;
} ZUMA_TOUCH_STATUS;

typedef struct _ZUMA_SPI_TEST_IN {
  uint32_t mux_val;    /* 0 = PERI_USER, 1 = OSCCLK_HSI0 */
  uint32_t div_val;    /* 0..15 */
  uint32_t qch_val;    /* e.g. 0x2, 0x3, 0x6, 0x7 */
  uint32_t usi_opt;    /* e.g. 0x0, 0x2 */
  uint32_t cs_mode;    /* 0 = manual CS, 1 = auto CS pre, 2 = auto CS post, 99 = UART loopback */
  uint32_t gate_val;   /* written to 0x2120, 0x20FC, 0x20BC (e.g. 0x0, 0x300000, 0x100000) */
  uint32_t pulse_usi;  /* 1 = pulse USI_CON 1->0 before SPI init */
  uint32_t do_goodix;  /* 1 = also run GoodixRead(0x10014, 16) */
} ZUMA_SPI_TEST_IN;

typedef struct _ZUMA_SPI_TEST_OUT {
  uint32_t loopback_ok;
  uint32_t loopback_rx;
  uint32_t lb_status;        /* S3C_SPI_STATUS right after loopback timeout or completion */
  uint32_t spi_regs[12];     /* 0x00, 0x04, ..., 0x2C during/after loopback (0x1C skipped) */
  uint32_t usi_ver;          /* 0xC0 */
  uint32_t usi_con;          /* 0xC4 */
  uint32_t usi_opt;          /* 0xC8 */
  uint32_t cmu_mux;          /* 0x101C */
  uint32_t cmu_div;          /* 0x181C */
  uint32_t cmu_qch;          /* 0x30CC */
  uint32_t cmu_ipclk;        /* 0x20FC */
  uint32_t cmu_pclk;         /* 0x2100 */
  uint32_t cmu_rstnsync;     /* 0x20BC */
  uint32_t goodix_ok;
  uint8_t  goodix_fw[16];
} ZUMA_SPI_TEST_OUT;
#pragma pack(pop)
