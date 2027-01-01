##
#  Google Pixel 8 (shiba / Tensor G3, Zuma)
#
#  SPDX-License-Identifier: BSD-2-Clause-Patent
##

[Defines]
  PLATFORM_NAME                  = shiba
  PLATFORM_GUID                  = 7F4A2D91-8C3B-4E15-A6D2-1B9E5C0F8A34
  PLATFORM_VERSION               = 0.1
  DSC_SPECIFICATION              = 0x00010005
  OUTPUT_DIRECTORY               = Build/shibaPkg
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = RELEASE|DEBUG
  SKUID_IDENTIFIER               = DEFAULT
  FLASH_DEFINITION               = shibaPkg/shiba.fdf
  USE_CUSTOM_DISPLAY_DRIVER      = 0

  #
  # SiliciumPkg.dsc.inc passes -D ENABLE_SECUREBOOT=$(ENABLE_SECUREBOOT) to the
  # compiler, so the variable must exist even when the build is driven directly
  # (UniXNU calls BaseTools' build, not build_uefi.py, which sets it).
  #
  ENABLE_SECUREBOOT              = 0

  #
  # UniXNU firmware: 0 builds a plain Mu-Silicium UEFI tree on its own,
  # 1 adds UniXNU, UniXNUDxe, UniXNURamDiskDxe and DarwinBoot. The UniXNU
  # release sets it in board.toml [firmware.defines] and adds the UniXNU
  # package paths to PACKAGES_PATH.
  #
  UNIXNU_PAYLOAD                 = 0

!include ZumaPkg/ZumaPkg.dsc.inc

[PcdsFixedAtBuild]
  #
  # DDR Memory
  #
  gArmTokenSpaceGuid.PcdSystemMemoryBase|0x80000000

  #
  # UEFI Stack (must match the "UEFI Stack" MemoryMapLib entry)
  #
  gArmPlatformTokenSpaceGuid.PcdCPUCoresStackBase|0xF9A00000
  gArmPlatformTokenSpaceGuid.PcdCPUCorePrimaryStackSize|0x00040000

  #
  # SMBIOS
  #
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemManufacturer|"Google"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemModel|"Pixel 8"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailModel|"shiba"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailSku|"Pixel_8_shiba"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemBoardModel|"Pixel 8"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosProcessorModel|"Google Tensor (Zuma)"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosProcessorPartNumber|"Zuma"

  #
  # Simple Frame Buffer: measured panel mode 1080x2400, 32 bpp a8r8g8b8
  #
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferWidth|1080
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferHeight|2400
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferColorDepth|32

[LibraryClasses]
  #
  # Memory Libraries
  #
  MemoryMapLib|shibaPkg/Library/MemoryMapLib/MemoryMapLib.inf

  #
  # SEC progress: paints the framebuffer once InitializeMemory() has returned.
  #
  PlatformPeiLib|ZumaPkg/Library/PlatformPeiLib/PlatformPeiLib.inf

  #
  # Read-only Zuma UFS bring-up (uses verbatim Google zuma/ufs-cal.h tables)
  #
  PlatformUfsLib|ZumaPkg/Library/PlatformUfsLib/PlatformUfsLib.inf
  UfsCalAdapterLib|SamsungPkg/Library/UfsCalAdapterLib/UfsCalAdapterLib.inf

!if $(UNIXNU_PAYLOAD) == 1
  #
  # UniXNU Libraries
  #
  UniXNULib|UniXNUPkg/Library/UniXNULib/UniXNULib.inf
!endif

[Components]
  SamsungPkg/Drivers/UfsDxe/UfsDxe.inf {
    <BuildOptions>
      *_*_*_CC_FLAGS = -DZUMA_UFS_STD_UTRD
  }

!if $(UNIXNU_PAYLOAD) == 1
  #
  # UniXNU: payload volume block device, boot menu, boot option registration,
  # FDT initrd block device and the XNU loader. HobLib and FdtLib come from
  # SiliciumPkg.dsc.inc.
  #
  shibaPkg/Driver/PayloadBlockIo/PayloadBlockIo.inf
  UniXNUPkg/Application/UniXNU/UniXNU.inf
  UniXNUPkg/Driver/UniXNUDxe/UniXNUDxe.inf
  UniXNUPkg/Driver/UniXNURamDiskDxe/UniXNURamDiskDxe.inf
  DarwinBootPkg/Driver/DarwinBoot.inf
!endif
