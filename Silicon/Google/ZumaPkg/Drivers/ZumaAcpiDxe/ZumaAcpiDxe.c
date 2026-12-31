/** @file
  Minimal ACPI table installer for Google Pixel 8 (shiba / Tensor G3 Zuma).

  All addresses, MPIDRs, GSIVs, and PSCI method are verified against live
  shiba_live.dtb (bootloader ripcurrent-17.0-15681527).

  Installs:
    - FADT (FACP, rev 6): HW-reduced, PSCI 1.0 SMC, S0ix capable
    - MADT (APIC, rev 5): GICv3 Distributor + Redistributor + 9 ARMv9 cores
    - GTDT (rev 3):       EL1/EL2 Generic Timer GSIVs (29, 30, 27, 26)
    - DSDT (rev 2):       Minimal \_SB scope with USB0 (DWC3 xHCI @ 0x11210000)

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <IndustryStandard/Acpi65.h>
#include <Library/BaseMemoryLib.h>
#include <Library/DebugLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/AcpiTable.h>
#include <Zuma.h>

#define ZUMA_OEM_ID        'G', 'O', 'O', 'G', 'L', 'E'
#define ZUMA_OEM_TABLE_ID  SIGNATURE_64 ('Z', 'U', 'M', 'A', ' ', ' ', ' ', ' ')
#define ZUMA_CREATOR_ID    SIGNATURE_32 ('Z', 'U', 'M', 'A')
#define ZUMA_OEM_REV       0x00000001U
#define ZUMA_CREATOR_REV   0x00000001U

#define ZUMA_CORE_COUNT    9U

#pragma pack (1)

typedef struct {
  EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_HEADER    Header;
  EFI_ACPI_6_5_GIC_STRUCTURE                             GicC[ZUMA_CORE_COUNT];
  EFI_ACPI_6_5_GIC_DISTRIBUTOR_STRUCTURE                 GicD;
  EFI_ACPI_6_5_GICR_STRUCTURE                            GicR;
} ZUMA_MADT;

#pragma pack ()

//
// Valid minimal AML DSDT containing:
//   DefinitionBlock ("", "DSDT", 2, "GOOGLE", "ZUMA    ", 1) {
//     Scope (\_SB) {
//       Device (USB0) {
//         Name (_HID, "PNP0D10")
//         Name (_CID, "PNP0D10")
//         Name (_UID, 0x00)
//         Name (_CCA, 0x00)
//         Name (_CRS, ResourceTemplate () {
//           Memory32Fixed (ReadWrite, 0x11210000, 0x00008000)
//           Interrupt (ResourceConsumer, Level, ActiveHigh, Exclusive) { 434 }
//         })
//       }
//     }
//   }
//
STATIC UINT8  mZumaDsdtAml[] = {
  // ACPI SDT Header (36 bytes) — checksum computed by AcpiTableDxe
  'D', 'S', 'D', 'T',                               // Signature
  0x00, 0x00, 0x00, 0x00,                           // Length (patched at runtime)
  0x02,                                             // Revision 2 (64-bit)
  0x00,                                             // Checksum
  ZUMA_OEM_ID,                                      // OemId
  'Z', 'U', 'M', 'A', ' ', ' ', ' ', ' ',           // OemTableId
  0x01, 0x00, 0x00, 0x00,                           // OemRevision
  'Z', 'U', 'M', 'A',                               // CreatorId
  0x01, 0x00, 0x00, 0x00,                           // CreatorRevision

  // Scope (\_SB) — 0x10 PkgLen ... (body=493B: _SB_(4) + CPU0..CPU8(259) + USB0(80) + GPU0(83) + UFS0(67), total=495B -> 0x4F, 0x1E)
  0x10, 0x4F, 0x1E,
  '_', 'S', 'B', '_',

  // Device (CPU0) — 0x5B 0x82 PkgLen "CPU0" (body=25B, total=26B -> 0x1A; total node=28B)
  0x5B, 0x82, 0x1A, 'C', 'P', 'U', '0',
  0x08, '_', 'H', 'I', 'D', 0x0D, 'A', 'C', 'P', 'I', '0', '0', '0', '7', 0x00,
  0x08, '_', 'U', 'I', 'D', 0x00,

  // Device (CPU1) — total node=28B
  0x5B, 0x82, 0x1A, 'C', 'P', 'U', '1',
  0x08, '_', 'H', 'I', 'D', 0x0D, 'A', 'C', 'P', 'I', '0', '0', '0', '7', 0x00,
  0x08, '_', 'U', 'I', 'D', 0x01,

  // Device (CPU2..CPU8) — body=26B, total=27B -> 0x1B; total node=29B each
  0x5B, 0x82, 0x1B, 'C', 'P', 'U', '2',
  0x08, '_', 'H', 'I', 'D', 0x0D, 'A', 'C', 'P', 'I', '0', '0', '0', '7', 0x00,
  0x08, '_', 'U', 'I', 'D', 0x0A, 0x02,

  0x5B, 0x82, 0x1B, 'C', 'P', 'U', '3',
  0x08, '_', 'H', 'I', 'D', 0x0D, 'A', 'C', 'P', 'I', '0', '0', '0', '7', 0x00,
  0x08, '_', 'U', 'I', 'D', 0x0A, 0x03,

  0x5B, 0x82, 0x1B, 'C', 'P', 'U', '4',
  0x08, '_', 'H', 'I', 'D', 0x0D, 'A', 'C', 'P', 'I', '0', '0', '0', '7', 0x00,
  0x08, '_', 'U', 'I', 'D', 0x0A, 0x04,

  0x5B, 0x82, 0x1B, 'C', 'P', 'U', '5',
  0x08, '_', 'H', 'I', 'D', 0x0D, 'A', 'C', 'P', 'I', '0', '0', '0', '7', 0x00,
  0x08, '_', 'U', 'I', 'D', 0x0A, 0x05,

  0x5B, 0x82, 0x1B, 'C', 'P', 'U', '6',
  0x08, '_', 'H', 'I', 'D', 0x0D, 'A', 'C', 'P', 'I', '0', '0', '0', '7', 0x00,
  0x08, '_', 'U', 'I', 'D', 0x0A, 0x06,

  0x5B, 0x82, 0x1B, 'C', 'P', 'U', '7',
  0x08, '_', 'H', 'I', 'D', 0x0D, 'A', 'C', 'P', 'I', '0', '0', '0', '7', 0x00,
  0x08, '_', 'U', 'I', 'D', 0x0A, 0x07,

  0x5B, 0x82, 0x1B, 'C', 'P', 'U', '8',
  0x08, '_', 'H', 'I', 'D', 0x0D, 'A', 'C', 'P', 'I', '0', '0', '0', '7', 0x00,
  0x08, '_', 'U', 'I', 'D', 0x0A, 0x08,

  // Device (USB0) — 0x5B 0x82 PkgLen "USB0" (verified: body=76B, total=78B -> 0x4E, 0x04)
  0x5B, 0x82, 0x4E, 0x04,
  'U', 'S', 'B', '0',

  // Name (_HID, "PNP0D10") — 14 bytes
  0x08, '_', 'H', 'I', 'D', 0x0D, 'P', 'N', 'P', '0', 'D', '1', '0', 0x00,
  // Name (_CID, "PNP0D10") — 14 bytes
  0x08, '_', 'C', 'I', 'D', 0x0D, 'P', 'N', 'P', '0', 'D', '1', '0', 0x00,
  // Name (_UID, 0x00) — 6 bytes
  0x08, '_', 'U', 'I', 'D', 0x00,
  // Name (_CCA, 0x00) — 6 bytes
  0x08, '_', 'C', 'C', 'A', 0x00,

  // Name (_CRS, Buffer (23) { ... }) — 31 bytes
  0x08, '_', 'C', 'R', 'S',
  0x11, 0x1A, 0x0A, 0x17,                           // BufferOp, PkgLen=26, BytePrefix 23
  // Memory32Fixed (ReadWrite, 0x11210000, 0x00008000) — 12 bytes
  0x86, 0x09, 0x00, 0x01,
  0x00, 0x00, 0x21, 0x11,                           // Base: 0x11210000
  0x00, 0x80, 0x00, 0x00,                           // Len:  0x00008000
  // Extended Interrupt Descriptor (Level, ActiveHigh, Exclusive, Consumer) — 9 bytes
  0x89, 0x06, 0x00, 0x01, 0x01,
  0xB2, 0x01, 0x00, 0x00,                           // GSIV 434 (SPI 402 + 32)
  // EndTag — 2 bytes
  0x79, 0x00,

  // Device (GPU0) — Mali-G715 CSF @ 0x1F000000 (size 0x480000), GSIVs 379/380/378 + DECON0 275/273
  // 0x5B 0x82 PkgLen "GPU0" (body=79B, total=81B -> 0x41, 0x05; total node=83B)
  0x5B, 0x82, 0x41, 0x05,
  'G', 'P', 'U', '0',
  // Name (_HID, "ZUMA0715") — 15 bytes
  0x08, '_', 'H', 'I', 'D', 0x0D, 'Z', 'U', 'M', 'A', '0', '7', '1', '5', 0x00,
  // Name (_UID, 0x00) — 6 bytes
  0x08, '_', 'U', 'I', 'D', 0x00,
  // Name (_CCA, 0x00) — 6 bytes
  0x08, '_', 'C', 'C', 'A', 0x00,
  // Name (_CRS, Buffer (39) { ... }) — 48 bytes
  0x08, '_', 'C', 'R', 'S',
  0x11, 0x2A, 0x0A, 0x27,                           // BufferOp, PkgLen=42, BytePrefix 39
  // Memory32Fixed (ReadWrite, 0x1F000000, 0x00480000) — 12 bytes
  0x86, 0x09, 0x00, 0x01,
  0x00, 0x00, 0x00, 0x1F,                           // Base: 0x1F000000
  0x00, 0x00, 0x48, 0x00,                           // Len:  0x00480000
  // Extended Interrupt Descriptor (Level, ActiveHigh, Exclusive, Consumer), 5 IRQs — 25 bytes
  0x89, 0x16, 0x00, 0x01, 0x05,
  0x7B, 0x01, 0x00, 0x00,                           // GSIV 379 (JOB, SPI 347 + 32)
  0x7C, 0x01, 0x00, 0x00,                           // GSIV 380 (MMU, SPI 348 + 32)
  0x7A, 0x01, 0x00, 0x00,                           // GSIV 378 (GPU, SPI 346 + 32)
  0x13, 0x01, 0x00, 0x00,                           // GSIV 275 (DECON0 frame_start, SPI 243 + 32)
  0x11, 0x01, 0x00, 0x00,                           // GSIV 273 (DECON0 extra/TE, SPI 241 + 32)
  // EndTag — 2 bytes
  0x79, 0x00,

  // Device (UFS0) — Tensor G3 UFSHCI @ 0x13200000 (size 0x2000), GSIV 498 (SPI 466 + 32, IE masked in v1)
  // 0x5B 0x82 PkgLen "UFS0" (body=63B, total=65B -> 0x41, 0x04; total node=67B)
  0x5B, 0x82, 0x41, 0x04,
  'U', 'F', 'S', '0',
  // Name (_HID, "ZUMAUFS0") — 15 bytes
  0x08, '_', 'H', 'I', 'D', 0x0D, 'Z', 'U', 'M', 'A', 'U', 'F', 'S', '0', 0x00,
  // Name (_UID, 0x00) — 6 bytes
  0x08, '_', 'U', 'I', 'D', 0x00,
  // Name (_CCA, 0x00) — 6 bytes
  0x08, '_', 'C', 'C', 'A', 0x00,
  // Name (_CRS, Buffer (23) { ... }) — 32 bytes
  0x08, '_', 'C', 'R', 'S',
  0x11, 0x1A, 0x0A, 0x17,                           // BufferOp, PkgLen=26, BytePrefix 23
  // Memory32Fixed (ReadWrite, 0x13200000, 0x00002000) — 12 bytes
  0x86, 0x09, 0x00, 0x01,
  0x00, 0x00, 0x20, 0x13,                           // Base: 0x13200000
  0x00, 0x20, 0x00, 0x00,                           // Len:  0x00002000
  // Extended Interrupt Descriptor (Level, ActiveHigh, Exclusive, Consumer) — 9 bytes
  0x89, 0x06, 0x00, 0x01, 0x01,
  0xF2, 0x01, 0x00, 0x00,                           // GSIV 498 (SPI 466 + 32)
  // EndTag — 2 bytes
  0x79, 0x00
};

STATIC
VOID
InitAcpiHeader (
  OUT EFI_ACPI_DESCRIPTION_HEADER  *Hdr,
  IN  UINT32                       Signature,
  IN  UINT32                       Length,
  IN  UINT8                        Revision
  )
{
  STATIC CONST UINT8  OemId[6] = { ZUMA_OEM_ID };

  ZeroMem (Hdr, Length);
  Hdr->Signature       = Signature;
  Hdr->Length          = Length;
  Hdr->Revision        = Revision;
  CopyMem (Hdr->OemId, OemId, sizeof (OemId));
  Hdr->OemTableId      = ZUMA_OEM_TABLE_ID;
  Hdr->OemRevision     = ZUMA_OEM_REV;
  Hdr->CreatorId       = ZUMA_CREATOR_ID;
  Hdr->CreatorRevision = ZUMA_CREATOR_REV;
}

STATIC
EFI_STATUS
InstallFadt (
  IN EFI_ACPI_TABLE_PROTOCOL  *AcpiTable
  )
{
  EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE  Fadt;
  UINTN                                      TableKey;

  InitAcpiHeader (
    &Fadt.Header,
    EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE_SIGNATURE,
    sizeof (Fadt),
    EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE_REVISION
    );

  Fadt.MinorVersion    = EFI_ACPI_6_5_FIXED_ACPI_DESCRIPTION_TABLE_MINOR_REVISION;
  Fadt.PreferredPmProfile = EFI_ACPI_6_5_PM_PROFILE_MOBILE;
  Fadt.Flags           = EFI_ACPI_6_5_HW_REDUCED_ACPI |
                         EFI_ACPI_6_5_LOW_POWER_S0_IDLE_CAPABLE;
  // Stage 5a: Disable PSCI_COMPLIANT in FADT.ArmBootArch for now — bootaa64.efi
  // (0x1004E070 -> 0x10194718 -> 0x1003132C) executes `smc #0` (PSCI_VERSION /
  // PSCI_MEM_PROTECT 0x84000013) which hangs in Tensor G3 EL3. With 0, it
  // returns STATUS_NOT_SUPPORTED cleanly and skips smc #0.
  Fadt.ArmBootArch     = 0;

  return AcpiTable->InstallAcpiTable (AcpiTable, &Fadt, sizeof (Fadt), &TableKey);
}

STATIC
EFI_STATUS
InstallMadt (
  IN EFI_ACPI_TABLE_PROTOCOL  *AcpiTable
  )
{
  ZUMA_MADT  Madt;
  UINTN      TableKey;
  UINTN      i;

  InitAcpiHeader (
    &Madt.Header.Header,
    EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_SIGNATURE,
    sizeof (Madt),
    EFI_ACPI_6_5_MULTIPLE_APIC_DESCRIPTION_TABLE_REVISION
    );

  // Use live boot CPU MPIDR_EL1 so Windows HAL matches the active redistributor
  // even if ABL boots UEFI on a non-zero core (e.g. Cortex-X3 0x800).
  UINT64  BootMpidr;
  __asm__ volatile ("mrs %0, mpidr_el1" : "=r" (BootMpidr));
  BootMpidr &= 0xFF00FFFFFFULL;

  EFI_PHYSICAL_ADDRESS  ParkingPage = 0;
  if (!EFI_ERROR (gBS->AllocatePages (AllocateAnyPages, EfiReservedMemoryType, 1, &ParkingPage))) {
    ZeroMem ((VOID *)(UINTN)ParkingPage, EFI_PAGE_SIZE);
  }

  STATIC CONST UINT64  CoreMpidrs[ZUMA_CORE_COUNT] = {
    0x000ULL, 0x100ULL, 0x200ULL, 0x300ULL, 0x400ULL,
    0x500ULL, 0x600ULL, 0x700ULL, 0x800ULL
  };
  UINTN  NextCore = 0;

  for (i = 0; i < ZUMA_CORE_COUNT; i++) {
    EFI_ACPI_6_5_GIC_STRUCTURE  *C = &Madt.GicC[i];
    UINT64                      Mpidr;

    if (i == 0) {
      Mpidr = BootMpidr;
    } else {
      while (NextCore < ZUMA_CORE_COUNT && CoreMpidrs[NextCore] == BootMpidr) {
        NextCore++;
      }
      Mpidr = (NextCore < ZUMA_CORE_COUNT) ? CoreMpidrs[NextCore++] : (UINT64)(i << 8);
    }

    C->Type                        = EFI_ACPI_6_5_GIC;
    C->Length                      = sizeof (EFI_ACPI_6_5_GIC_STRUCTURE);
    C->CPUInterfaceNumber          = (UINT32)i;
    C->AcpiProcessorUid            = (UINT32)i;
    C->Flags                       = EFI_ACPI_6_5_GIC_ENABLED;
    C->MPIDR                       = Mpidr;
    C->GICRBaseAddress             = 0;
    C->ParkingProtocolVersion      = 1;
    C->ParkedAddress               = (UINT64)ParkingPage;
    C->PerformanceInterruptGsiv    = 23; // PPI 7 (16 + 7)
    C->VGICMaintenanceInterrupt    = 25; // PPI 9 (16 + 9)
  }

  // GICv3 Distributor @ 0x10400000
  Madt.GicD.Type                   = EFI_ACPI_6_5_GICD;
  Madt.GicD.Length                 = sizeof (EFI_ACPI_6_5_GIC_DISTRIBUTOR_STRUCTURE);
  Madt.GicD.GicId                  = 0;
  Madt.GicD.PhysicalBaseAddress    = ZUMA_GICD_BASE;
  Madt.GicD.GicVersion             = EFI_ACPI_6_5_GIC_V3;

  // GICv3 Redistributor range @ 0x10440000, size 0x200000
  Madt.GicR.Type                   = EFI_ACPI_6_5_GICR;
  Madt.GicR.Length                 = sizeof (EFI_ACPI_6_5_GICR_STRUCTURE);
  Madt.GicR.DiscoveryRangeBaseAddress = ZUMA_GICR_BASE;
  Madt.GicR.DiscoveryRangeLength   = ZUMA_GICR_SIZE;

  return AcpiTable->InstallAcpiTable (AcpiTable, &Madt, sizeof (Madt), &TableKey);
}

STATIC
EFI_STATUS
InstallGtdt (
  IN EFI_ACPI_TABLE_PROTOCOL  *AcpiTable
  )
{
  EFI_ACPI_6_5_GENERIC_TIMER_DESCRIPTION_TABLE  Gtdt;
  UINTN                                         TableKey;

  InitAcpiHeader (
    &Gtdt.Header,
    EFI_ACPI_6_5_GENERIC_TIMER_DESCRIPTION_TABLE_SIGNATURE,
    sizeof (Gtdt),
    EFI_ACPI_6_5_GENERIC_TIMER_DESCRIPTION_TABLE_REVISION
    );

  Gtdt.CntControlBasePhysicalAddress = 0xFFFFFFFFFFFFFFFFULL;
  Gtdt.CntReadBasePhysicalAddress    = 0xFFFFFFFFFFFFFFFFULL;

  // Verified from shiba_live.dtb: PPI 13->29, 14->30, 11->27, 10->26 (active-low level)
  Gtdt.SecurePL1TimerGSIV            = 29;
  Gtdt.SecurePL1TimerFlags           = EFI_ACPI_6_5_GTDT_TIMER_FLAG_TIMER_INTERRUPT_POLARITY;
  Gtdt.NonSecurePL1TimerGSIV         = 30;
  Gtdt.NonSecurePL1TimerFlags        = EFI_ACPI_6_5_GTDT_TIMER_FLAG_TIMER_INTERRUPT_POLARITY;
  Gtdt.VirtualTimerGSIV              = 27;
  Gtdt.VirtualTimerFlags             = EFI_ACPI_6_5_GTDT_TIMER_FLAG_TIMER_INTERRUPT_POLARITY;
  Gtdt.NonSecurePL2TimerGSIV         = 26;
  Gtdt.NonSecurePL2TimerFlags        = EFI_ACPI_6_5_GTDT_TIMER_FLAG_TIMER_INTERRUPT_POLARITY;

  return AcpiTable->InstallAcpiTable (AcpiTable, &Gtdt, sizeof (Gtdt), &TableKey);
}

STATIC
EFI_STATUS
InstallDsdt (
  IN EFI_ACPI_TABLE_PROTOCOL  *AcpiTable
  )
{
  UINT32  Len = (UINT32)sizeof (mZumaDsdtAml);
  UINTN   TableKey;

  // Patch exact DSDT header length
  mZumaDsdtAml[4] = (UINT8)(Len & 0xFFU);
  mZumaDsdtAml[5] = (UINT8)((Len >> 8) & 0xFFU);
  mZumaDsdtAml[6] = (UINT8)((Len >> 16) & 0xFFU);
  mZumaDsdtAml[7] = (UINT8)((Len >> 24) & 0xFFU);

  return AcpiTable->InstallAcpiTable (AcpiTable, mZumaDsdtAml, Len, &TableKey);
}

EFI_STATUS
EFIAPI
ZumaAcpiDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_ACPI_TABLE_PROTOCOL  *AcpiTable;
  EFI_STATUS               Status;

  Status = gBS->LocateProtocol (&gEfiAcpiTableProtocolGuid, NULL, (VOID **)&AcpiTable);
  if (EFI_ERROR (Status)) {
    DEBUG ((DEBUG_ERROR, "ZumaAcpiDxe: Locate AcpiTableProtocol failed: %r\n", Status));
    return Status;
  }

  Status = InstallDsdt (AcpiTable);
  ZumaLogMark (0xC0, (UINT32)Status);
  Status = InstallFadt (AcpiTable);
  ZumaLogMark (0xC1, (UINT32)Status);
  Status = InstallMadt (AcpiTable);
  ZumaLogMark (0xC2, (UINT32)Status);
  Status = InstallGtdt (AcpiTable);
  ZumaLogMark (0xC3, (UINT32)Status);

  return EFI_SUCCESS;
}
