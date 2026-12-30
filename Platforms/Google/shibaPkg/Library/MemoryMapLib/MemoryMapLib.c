/** @file
  Pixel 8 (shiba / Tensor G3 zuma) physical memory map for Mu-Silicium.

  Addresses come from live shiba MP1.0 /proc/iomem and /sys/firmware/fdt
  (bootloader ripcurrent-17.0-15681527).

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Library/MemoryMapLib.h>

STATIC
EFI_MEMORY_REGION_DESCRIPTOR
gMemoryDescriptor[] = {
  // Name, Address, Length, HobOption, ResourceType, ResourceAttribute, MemoryType, ArmAttribute

  // Low-bank DDR hole between abl@f8800000 (+16 MiB) and dss_log_reserved@fd3f0000
  {"UEFI FD",            0xF9800000, 0x00200000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK},
  {"UEFI Stack",         0xF9A00000, 0x00040000, AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK},
  {"Display Reserved",   0xFAC00000, 0x009E4000, AddMem, MEM_RES, SYS_MEM_CAP, Reserv, WRITE_THROUGH},
  {"DXE Heap",           0xFB600000, 0x01DF0000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK},

  // ramoops / pstore persistent log window (4 MiB, uncached so marks survive warm reset)
  {"Ramoops Log",        0xFD3FF000, 0x00400000, AddMem, MEM_RES, UNCACHEABLE, Reserv, UNCACHED_UNBUFFERED},

  // Low-bank clean System RAM slices (verified against shiba_live.dtb reserved-memory + iomem.txt)
  {"Low RAM 0",          0x82000000,  0x0E000000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK},
  {"Low RAM 1",          0x97400000,  0x18C00000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK},
  {"Low RAM 2",          0xC0000000,  0x03000000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK},
  {"Low RAM 3",          0xC3090000,  0x15070000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK},
  {"Low RAM 5",          0xDE020000,  0x01FE0000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK},
  {"Low RAM 6",          0xE3800000,  0x04800000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK},
  {"Low RAM 7",          0xEB000000,  0x0B200000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK},
  {"Low RAM 8",          0xF6201000,  0x025FF000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,   WRITE_BACK},

  // High RAM window (inside 0x881000000..0x9B2600000, clear of reserved regions):
  // 0x884000000..0x9B2600000 = 4,838 MiB
  {"High RAM",           0x884000000, 0x12E600000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,  WRITE_BACK},
  // Reusable shared-dma-pool CMA regions from DTB (normal NS DRAM, unused on Windows):
  // vscaler (52 MiB) + faprev (24 MiB) + vframe (512 MiB) = 0x9BE400000..0x9E3000000
  {"High CMA 0",         0x9BE400000, 0x024C00000, AddMem, SYS_MEM, SYS_MEM_CAP, Conv,  WRITE_BACK},
  // vstream (72 MiB) = 0x9FB800000..0xA00000000
  {"High CMA 1",         0x9FB800000, 0x04800000,  AddMem, SYS_MEM, SYS_MEM_CAP, Conv,  WRITE_BACK},

  // Register Regions (live DTB / iomem)
  {"GICD",               0x10400000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"GICR",               0x10440000, 0x00200000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"Watchdog CL0",       0x10060000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"Watchdog CL1",       0x10070000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"UART",               0x10870000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"HSI2C TCPC",         0x10CB0000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"S2MPU HSI0",         0x11070000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"USB PHY",            0x11100000, 0x00050000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"DWC3 USB",           0x11210000, 0x00010000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"SYSREG UFS",         0x13020000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"UFS",                0x13200000, 0x00100000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"ACPM Mailbox",       0x15110000, 0x00001000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"ACPM SRAM",          0x15700000, 0x00058000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"DRM Decon",          0x19470000, 0x00006000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE},
  {"DRM Decon1",         0x19471000, 0x00006000, AddDev, MMAP_IO, UNCACHEABLE, MmIO,   NS_DEVICE}
};

VOID
GetMemoryMap (
  OUT EFI_MEMORY_REGION_DESCRIPTOR **MemoryDescriptor,
  OUT UINT8                         *MemoryDescriptorCount)
{
  *MemoryDescriptor      = gMemoryDescriptor;
  *MemoryDescriptorCount = ARRAY_SIZE (gMemoryDescriptor);
}
