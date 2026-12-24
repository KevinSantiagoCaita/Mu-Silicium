/** @file
  Pass-through IoMmuLib for platforms without an EFI IOMMU protocol (shiba).
  SiliciumPkg binds MdeModulePkg/Library/IoMmuLib which returns EFI_NOT_READY
  when gEdkiiIoMmuProtocolGuid is absent, causing NonDiscoverablePciDeviceDxe's
  CoherentPciIoMap() to fail and leaving XhciDxe with MemPool == NULL.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Uefi.h>
#include <Library/IoMmuLib.h>
#include <Library/UefiBootServicesTableLib.h>

BOOLEAN
EFIAPI
IoMmuIsPresent (
  VOID
  )
{
  return FALSE;
}

EFI_STATUS
EFIAPI
IoMmuMap (
  IN     EDKII_IOMMU_OPERATION  Operation,
  IN     VOID                   *HostAddress,
  IN OUT UINTN                  *NumberOfBytes,
  OUT    EFI_PHYSICAL_ADDRESS   *DeviceAddress,
  OUT    VOID                   **Mapping
  )
{
  if ((HostAddress == NULL) || (NumberOfBytes == NULL) || (DeviceAddress == NULL) || (Mapping == NULL)) {
    return EFI_INVALID_PARAMETER;
  }

  *DeviceAddress = (EFI_PHYSICAL_ADDRESS)(UINTN)HostAddress;
  *Mapping       = NULL;
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
IoMmuUnmap (
  IN VOID  *Mapping
  )
{
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
IoMmuAllocateBuffer (
  IN     EFI_ALLOCATE_TYPE  Type,
  IN     EFI_MEMORY_TYPE    MemoryType,
  IN     UINTN              Pages,
  IN OUT VOID               **HostAddress,
  IN     UINT64             Attributes
  )
{
  EFI_STATUS            Status;
  EFI_PHYSICAL_ADDRESS  Addr;

  if (HostAddress == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  Addr   = (EFI_PHYSICAL_ADDRESS)(UINTN)*HostAddress;
  Status = gBS->AllocatePages (Type, MemoryType, Pages, &Addr);
  if (!EFI_ERROR (Status)) {
    *HostAddress = (VOID *)(UINTN)Addr;
  }

  return Status;
}

EFI_STATUS
EFIAPI
IoMmuFreeBuffer (
  IN UINTN  Pages,
  IN VOID   *HostAddress
  )
{
  if (HostAddress == NULL) {
    return EFI_INVALID_PARAMETER;
  }

  return gBS->FreePages ((EFI_PHYSICAL_ADDRESS)(UINTN)HostAddress, Pages);
}

EFI_STATUS
EFIAPI
IoMmuSetAttribute (
  IN EFI_HANDLE  DeviceHandle,
  IN VOID        *Mapping,
  IN UINT64      IoMmuAccess
  )
{
  return EFI_SUCCESS;
}

EFI_STATUS
EFIAPI
IoMmuSetAttributeById (
  IN UINT64  IommuBase,
  IN UINT32  DmaId,
  IN VOID    *Mapping,
  IN UINT64  IoMmuAccess
  )
{
  return EFI_SUCCESS;
}
