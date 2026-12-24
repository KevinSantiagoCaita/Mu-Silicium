##
#  Google Tensor G3 (Zuma) silicon package
#
#  SPDX-License-Identifier: BSD-2-Clause-Patent
##

[Defines]
  #
  # Timer: the bootloader leaves CNTFRQ_EL0 = 24.576 MHz and the physical
  # counter running, so use the physical timer (same choice as Exynos).
  #
  USE_PHYSICAL_TIMER                         = 1

  #
  # CNTFRQ_EL0 is programmed by ABL; no empty-register errata workaround.
  #
  HAS_CNTFRQ_EL0_EMPTY_ERRATA                = 0

#
# SamsungPkg brings the SEC/DXE defaults and, through it, SiliciumPkg. Its
# null GPU/PMIC/USB libraries are unused on shiba; the UFS library class is
# overridden below with the Zuma implementation.
#
!include SamsungPkg/SamsungPkg.dsc.inc

[BuildOptions]
  #
  # Cortex-A55/A76/X1 on Zuma are ARMv8.2-A implementations.
  #
  *_*_AARCH64_CC_FLAGS = -march=armv8.2-a+crypto

[PcdsFixedAtBuild]
  #
  # ACPI
  #
  gEfiMdeModulePkgTokenSpaceGuid.PcdAcpiDefaultOemId|"GOOGLE"

  #
  # CPU: 4x Cortex-A55 + 2x Cortex-A76 + 2x Cortex-X1, three clusters
  #
  gArmPlatformTokenSpaceGuid.PcdCoreCount|9
  gArmPlatformTokenSpaceGuid.PcdClusterCount|3

  #
  # GIC: distributor @0x10400000 (+64 KiB), redistributors @0x10440000 (+1 MiB)
  #
  gArmTokenSpaceGuid.PcdGicDistributorBase|0x10400000
  gArmTokenSpaceGuid.PcdGicRedistributorsBase|0x10440000

[LibraryClasses]
  #
  # SEC
  #
  PlatformSecLib|ZumaPkg/Library/PlatformSecLib/PlatformSecLib.inf

  #
  # Storage (overrides the Samsung null implementation)
  #
  # Stage 1: PlatformUfsLib deferred to Stage 4 (Zuma UFS PHY calibration)

  #
  # Boot manager: print bring-up state to framebuffer console and halt.
  #
  DeviceBootManagerLib|ZumaPkg/Library/DeviceBootManagerLib/DeviceBootManagerLib.inf
  NonDiscoverableDeviceRegistrationLib|MdeModulePkg/Library/NonDiscoverableDeviceRegistrationLib/NonDiscoverableDeviceRegistrationLib.inf
  IoMmuLib|ZumaPkg/Library/IoMmuLibNull/IoMmuLibNull.inf

  #
  # Persistent logging: mirror all SerialPort/DEBUG/exception output to
  # Linux pstore console-ramoops-0 at 0xFD3FF000 so logs are readable over
  # ADB after reboot without taking photos.
  #
  SerialPortLib|ZumaPkg/Library/RamoopsSerialPortLib/RamoopsSerialPortLib.inf
  DebugLib|MdePkg/Library/BaseDebugLibSerialPort/BaseDebugLibSerialPort.inf

[Components]
  #
  # Boot progress marker: paints the framebuffer from the first DXE dispatch.
  #
  ZumaPkg/Drivers/ZumaProgressDxe/ZumaProgressDxe.inf

  #
  # Chip info: UfsDxe locates gEfiChipInfoProtocolGuid and reads GetRevision.
  # UfsDxe itself is declared by SamsungPkg.dsc.inc above.
  #
  ZumaPkg/Drivers/ZumaChipInfoDxe/ZumaChipInfoDxe.inf

  #
  # Stage 2c: DWC3 Host Mode + EDK2 Non-Discoverable xHCI Controller
  #
  ZumaPkg/Drivers/ZumaXhciDxe/ZumaXhciDxe.inf
  MdeModulePkg/Bus/Pci/NonDiscoverablePciDeviceDxe/NonDiscoverablePciDeviceDxe.inf
  MdeModulePkg/Bus/Pci/XhciDxe/XhciDxe.inf

  #
  # Stage 3: Minimal Zuma ACPI tables (DSDT, FADT, MADT, GTDT)
  #
  MdeModulePkg/Universal/Acpi/AcpiTableDxe/AcpiTableDxe.inf
  ZumaPkg/Drivers/ZumaAcpiDxe/ZumaAcpiDxe.inf
