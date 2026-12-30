/*
 * ZumaMali.c - Minimal pure-WDM bring-up probe driver for Google Tensor G3
 * (zuma) Mali-G715 CSF GPU (ACPI\ZUMA0715).
 *
 * Pure WDM (<ntddk.h> only, zero Wdf01000 dependency).
 * Maps the GPU MMIO window, counts translated IRQ resources, reads the
 * verified Mali CSF global registers (arch 11+ offsets), and stores them as
 * REG_DWORD values under:
 *   HKLM\SYSTEM\CurrentControlSet\Services\ZumaMali\Parameters
 */

#include <ntddk.h>

/* Mali-G715 CSF GLOBAL register offsets (verified vs Panthor / rk3588gpu-win regs.h) */
#define MALI_GPU_ID              0x0000
#define MALI_L2_FEATURES         0x0004
#define MALI_CORE_FEATURES       0x0008
#define MALI_TILER_FEATURES      0x000C
#define MALI_MEM_FEATURES        0x0010
#define MALI_MMU_FEATURES        0x0014
#define MALI_AS_PRESENT          0x0018
#define MALI_CSF_ID              0x001C
#define MALI_L2_CONFIG           0x0048
#define MALI_GPU_FEATURES_LO     0x0060
#define MALI_GPU_FEATURES_HI     0x0064
#define MALI_SHADER_PRESENT_LO   0x0100
#define MALI_SHADER_PRESENT_HI   0x0104
#define MALI_TILER_PRESENT_LO    0x0110
#define MALI_TILER_PRESENT_HI    0x0114
#define MALI_L2_PRESENT_LO       0x0120
#define MALI_L2_PRESENT_HI       0x0124
#define MALI_REVID               0x0280
#define MALI_COHERENCY_FEATURES  0x0300
#define MALI_COHERENCY_PROTOCOL  0x0304
#define MALI_MCU_STATUS          0x0704

typedef struct _DEVICE_EXTENSION {
    PDEVICE_OBJECT LowerDevice;
    PUCHAR         MmioBase;
    ULONG          MmioSize;
    PHYSICAL_ADDRESS MmioPhys;
    ULONG          IrqCount;
} DEVICE_EXTENSION, *PDEVICE_EXTENSION;

DRIVER_INITIALIZE DriverEntry;
DRIVER_ADD_DEVICE ZumaMaliAddDevice;
DRIVER_UNLOAD     ZumaMaliUnload;
DRIVER_DISPATCH   ZumaMaliDispatchPnp;
DRIVER_DISPATCH   ZumaMaliDispatchPower;
IO_COMPLETION_ROUTINE ZumaMaliForwardComplete;

static
VOID
ZumaMaliWriteDword(
    _In_ HANDLE KeyHandle,
    _In_ PCWSTR Name,
    _In_ ULONG  Value
    )
{
    UNICODE_STRING ValName;
    RtlInitUnicodeString(&ValName, Name);
    (VOID)ZwSetValueKey(KeyHandle, &ValName, 0, REG_DWORD, &Value, sizeof(Value));
}

static
VOID
ZumaMaliDumpRegsToRegistry(
    _In_ PDEVICE_EXTENSION Ext
    )
{
    UNICODE_STRING    KeyPath;
    OBJECT_ATTRIBUTES ObjAttr;
    HANDLE            KeyHandle = NULL;
    NTSTATUS          Status;

    RtlInitUnicodeString(&KeyPath, L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\ZumaMali\\Parameters");
    InitializeObjectAttributes(&ObjAttr, &KeyPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);

    Status = ZwCreateKey(&KeyHandle, KEY_SET_VALUE, &ObjAttr, 0, NULL, REG_OPTION_NON_VOLATILE, NULL);
    if (!NT_SUCCESS(Status)) {
        return;
    }

    ZumaMaliWriteDword(KeyHandle, L"MmioPhysLo", Ext->MmioPhys.LowPart);
    ZumaMaliWriteDword(KeyHandle, L"MmioPhysHi", (ULONG)Ext->MmioPhys.HighPart);
    ZumaMaliWriteDword(KeyHandle, L"MmioSize", Ext->MmioSize);
    ZumaMaliWriteDword(KeyHandle, L"IrqCount", Ext->IrqCount);

    if (Ext->MmioBase != NULL && Ext->MmioSize >= 0x1000) {
        ZumaMaliWriteDword(KeyHandle, L"GpuId",             READ_REGISTER_ULONG((PULONG)(Ext->MmioBase + MALI_GPU_ID)));
        ZumaMaliWriteDword(KeyHandle, L"L2Features",        READ_REGISTER_ULONG((PULONG)(Ext->MmioBase + MALI_L2_FEATURES)));
        ZumaMaliWriteDword(KeyHandle, L"CoreFeatures",      READ_REGISTER_ULONG((PULONG)(Ext->MmioBase + MALI_CORE_FEATURES)));
        ZumaMaliWriteDword(KeyHandle, L"TilerFeatures",     READ_REGISTER_ULONG((PULONG)(Ext->MmioBase + MALI_TILER_FEATURES)));
        ZumaMaliWriteDword(KeyHandle, L"MemFeatures",       READ_REGISTER_ULONG((PULONG)(Ext->MmioBase + MALI_MEM_FEATURES)));
        ZumaMaliWriteDword(KeyHandle, L"MmuFeatures",       READ_REGISTER_ULONG((PULONG)(Ext->MmioBase + MALI_MMU_FEATURES)));
        ZumaMaliWriteDword(KeyHandle, L"AsPresent",         READ_REGISTER_ULONG((PULONG)(Ext->MmioBase + MALI_AS_PRESENT)));
        ZumaMaliWriteDword(KeyHandle, L"CsfId",             READ_REGISTER_ULONG((PULONG)(Ext->MmioBase + MALI_CSF_ID)));
        ZumaMaliWriteDword(KeyHandle, L"L2Config",          READ_REGISTER_ULONG((PULONG)(Ext->MmioBase + MALI_L2_CONFIG)));
        ZumaMaliWriteDword(KeyHandle, L"GpuFeaturesLo",     READ_REGISTER_ULONG((PULONG)(Ext->MmioBase + MALI_GPU_FEATURES_LO)));
        ZumaMaliWriteDword(KeyHandle, L"GpuFeaturesHi",     READ_REGISTER_ULONG((PULONG)(Ext->MmioBase + MALI_GPU_FEATURES_HI)));
        ZumaMaliWriteDword(KeyHandle, L"ShaderPresentLo",   READ_REGISTER_ULONG((PULONG)(Ext->MmioBase + MALI_SHADER_PRESENT_LO)));
        ZumaMaliWriteDword(KeyHandle, L"ShaderPresentHi",   READ_REGISTER_ULONG((PULONG)(Ext->MmioBase + MALI_SHADER_PRESENT_HI)));
        ZumaMaliWriteDword(KeyHandle, L"TilerPresentLo",    READ_REGISTER_ULONG((PULONG)(Ext->MmioBase + MALI_TILER_PRESENT_LO)));
        ZumaMaliWriteDword(KeyHandle, L"TilerPresentHi",    READ_REGISTER_ULONG((PULONG)(Ext->MmioBase + MALI_TILER_PRESENT_HI)));
        ZumaMaliWriteDword(KeyHandle, L"L2PresentLo",       READ_REGISTER_ULONG((PULONG)(Ext->MmioBase + MALI_L2_PRESENT_LO)));
        ZumaMaliWriteDword(KeyHandle, L"L2PresentHi",       READ_REGISTER_ULONG((PULONG)(Ext->MmioBase + MALI_L2_PRESENT_HI)));
        ZumaMaliWriteDword(KeyHandle, L"RevId",             READ_REGISTER_ULONG((PULONG)(Ext->MmioBase + MALI_REVID)));
        ZumaMaliWriteDword(KeyHandle, L"CoherencyFeatures", READ_REGISTER_ULONG((PULONG)(Ext->MmioBase + MALI_COHERENCY_FEATURES)));
        ZumaMaliWriteDword(KeyHandle, L"CoherencyProtocol", READ_REGISTER_ULONG((PULONG)(Ext->MmioBase + MALI_COHERENCY_PROTOCOL)));
        ZumaMaliWriteDword(KeyHandle, L"McuStatus",         READ_REGISTER_ULONG((PULONG)(Ext->MmioBase + MALI_MCU_STATUS)));
    }

    ZwClose(KeyHandle);
}

static
VOID
ZumaMaliUnmapResources(
    _In_ PDEVICE_EXTENSION Ext
    )
{
    if (Ext->MmioBase != NULL) {
        MmUnmapIoSpace(Ext->MmioBase, Ext->MmioSize);
        Ext->MmioBase = NULL;
        Ext->MmioSize = 0;
    }
}

NTSTATUS
ZumaMaliForwardComplete(
    _In_     PDEVICE_OBJECT DeviceObject,
    _In_     PIRP           Irp,
    _In_opt_ PVOID          Context
    )
{
    UNREFERENCED_PARAMETER(DeviceObject);
    UNREFERENCED_PARAMETER(Irp);

    if (Context != NULL) {
        KeSetEvent((PKEVENT)Context, IO_NO_INCREMENT, FALSE);
    }

    return STATUS_MORE_PROCESSING_REQUIRED;
}

static
NTSTATUS
ZumaMaliForwardSync(
    _In_ PDEVICE_EXTENSION Ext,
    _In_ PIRP              Irp
    )
{
    KEVENT   Event;
    NTSTATUS Status;

    KeInitializeEvent(&Event, NotificationEvent, FALSE);
    IoCopyCurrentIrpStackLocationToNext(Irp);
    IoSetCompletionRoutine(Irp, ZumaMaliForwardComplete, &Event, TRUE, TRUE, TRUE);

    Status = IoCallDriver(Ext->LowerDevice, Irp);
    if (Status == STATUS_PENDING) {
        KeWaitForSingleObject(&Event, Executive, KernelMode, FALSE, NULL);
        Status = Irp->IoStatus.Status;
    }

    return Status;
}

static
VOID
ZumaMaliStartDevice(
    _In_ PDEVICE_EXTENSION Ext,
    _In_ PIRP              Irp
    )
{
    PIO_STACK_LOCATION               Stack = IoGetCurrentIrpStackLocation(Irp);
    PCM_RESOURCE_LIST                ResList = Stack->Parameters.StartDevice.AllocatedResourcesTranslated;
    ULONG                            i, j;

    ZumaMaliUnmapResources(Ext);
    Ext->IrqCount = 0;
    Ext->MmioPhys.QuadPart = 0;

    if (ResList != NULL) {
        for (i = 0; i < ResList->Count; i++) {
            PCM_PARTIAL_RESOURCE_LIST Partial = &ResList->List[i].PartialResourceList;
            for (j = 0; j < Partial->Count; j++) {
                PCM_PARTIAL_RESOURCE_DESCRIPTOR Desc = &Partial->PartialDescriptors[j];
                if (Desc->Type == CmResourceTypeMemory && Ext->MmioBase == NULL) {
                    Ext->MmioPhys = Desc->u.Memory.Start;
                    Ext->MmioSize = Desc->u.Memory.Length;
                    Ext->MmioBase = (PUCHAR)MmMapIoSpaceEx(
                        Desc->u.Memory.Start,
                        Desc->u.Memory.Length,
                        PAGE_READWRITE | PAGE_NOCACHE
                        );
                    if (Ext->MmioBase == NULL) {
                        Ext->MmioSize = 0;
                    }
                } else if (Desc->Type == CmResourceTypeInterrupt) {
                    Ext->IrqCount++;
                }
            }
        }
    }

    ZumaMaliDumpRegsToRegistry(Ext);
}

NTSTATUS
ZumaMaliDispatchPnp(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP           Irp
    )
{
    PDEVICE_EXTENSION  Ext   = (PDEVICE_EXTENSION)DeviceObject->DeviceExtension;
    PIO_STACK_LOCATION Stack = IoGetCurrentIrpStackLocation(Irp);
    NTSTATUS           Status;

    switch (Stack->MinorFunction) {
    case IRP_MN_START_DEVICE:
        Status = ZumaMaliForwardSync(Ext, Irp);
        if (NT_SUCCESS(Status)) {
            ZumaMaliStartDevice(Ext, Irp);
        }
        Irp->IoStatus.Status = Status;
        IoCompleteRequest(Irp, IO_NO_INCREMENT);
        return Status;

    case IRP_MN_QUERY_STOP_DEVICE:
    case IRP_MN_CANCEL_STOP_DEVICE:
    case IRP_MN_QUERY_REMOVE_DEVICE:
    case IRP_MN_CANCEL_REMOVE_DEVICE:
        Irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(Ext->LowerDevice, Irp);

    case IRP_MN_STOP_DEVICE:
    case IRP_MN_SURPRISE_REMOVAL:
        ZumaMaliUnmapResources(Ext);
        Irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(Ext->LowerDevice, Irp);

    case IRP_MN_REMOVE_DEVICE:
        ZumaMaliUnmapResources(Ext);
        Irp->IoStatus.Status = STATUS_SUCCESS;
        IoSkipCurrentIrpStackLocation(Irp);
        Status = IoCallDriver(Ext->LowerDevice, Irp);
        IoDetachDevice(Ext->LowerDevice);
        IoDeleteDevice(DeviceObject);
        return Status;

    default:
        IoSkipCurrentIrpStackLocation(Irp);
        return IoCallDriver(Ext->LowerDevice, Irp);
    }
}

NTSTATUS
ZumaMaliDispatchPower(
    _In_ PDEVICE_OBJECT DeviceObject,
    _In_ PIRP           Irp
    )
{
    PDEVICE_EXTENSION Ext = (PDEVICE_EXTENSION)DeviceObject->DeviceExtension;

    PoStartNextPowerIrp(Irp);
    IoSkipCurrentIrpStackLocation(Irp);
    return PoCallDriver(Ext->LowerDevice, Irp);
}

NTSTATUS
ZumaMaliAddDevice(
    _In_ PDRIVER_OBJECT DriverObject,
    _In_ PDEVICE_OBJECT PhysicalDeviceObject
    )
{
    PDEVICE_OBJECT    Fdo = NULL;
    PDEVICE_EXTENSION Ext = NULL;
    NTSTATUS          Status;

    Status = IoCreateDevice(
        DriverObject,
        sizeof(DEVICE_EXTENSION),
        NULL,
        FILE_DEVICE_UNKNOWN,
        FILE_DEVICE_SECURE_OPEN,
        FALSE,
        &Fdo
        );
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    Ext = (PDEVICE_EXTENSION)Fdo->DeviceExtension;
    RtlZeroMemory(Ext, sizeof(*Ext));

    Ext->LowerDevice = IoAttachDeviceToDeviceStack(Fdo, PhysicalDeviceObject);
    if (Ext->LowerDevice == NULL) {
        IoDeleteDevice(Fdo);
        return STATUS_NO_SUCH_DEVICE;
    }

    Fdo->Flags |= (Ext->LowerDevice->Flags & (DO_POWER_PAGABLE | DO_BUFFERED_IO | DO_DIRECT_IO));
    Fdo->Flags &= ~DO_DEVICE_INITIALIZING;

    return STATUS_SUCCESS;
}

VOID
ZumaMaliUnload(
    _In_ PDRIVER_OBJECT DriverObject
    )
{
    UNREFERENCED_PARAMETER(DriverObject);
}

NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT  DriverObject,
    _In_ PUNICODE_STRING RegistryPath
    )
{
    UNREFERENCED_PARAMETER(RegistryPath);

    DriverObject->DriverExtension->AddDevice       = ZumaMaliAddDevice;
    DriverObject->DriverUnload                     = ZumaMaliUnload;
    DriverObject->MajorFunction[IRP_MJ_PNP]        = ZumaMaliDispatchPnp;
    DriverObject->MajorFunction[IRP_MJ_POWER]      = ZumaMaliDispatchPower;

    return STATUS_SUCCESS;
}
