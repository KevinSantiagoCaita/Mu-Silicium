/** @file
  ZumaMali v1 - Minimal KMDF ARM64 bring-up driver for Google Tensor G3
  Mali-G715 CSF GPU (ACPI\ZUMA0715, MMIO 0x1F000000, size 0x480000).

  Verified from live shiba_live.dtb & dmesg.txt:
    - MMIO: 0x1F000000 - 0x1F47FFFF (4.5 MB)
    - IRQs: JOB=379 (SPI 347), MMU=380 (SPI 348), GPU=378 (SPI 346)
    - GPU:  arch 11.8.10 r1p2, L2_FEATURES 0x08140306, max 890 MHz
    - PD:   exynos-pd 15461a80.pd-g3d (already on at boot)

  v1 probes live Mali-G715 CSF registers, records them under the driver's
  Parameters registry key, and exposes \\.\ZumaMali (IOCTL_ZUMAMALI_GET_INFO)
  as the foundation for CSF firmware boot and Panthor-based WDDM/3D work.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <ntddk.h>
#include <wdf.h>

#define IOCTL_ZUMAMALI_GET_INFO  CTL_CODE(FILE_DEVICE_UNKNOWN, 0x800, METHOD_BUFFERED, FILE_ANY_ACCESS)

/* Mali-G715 CSF GLOBAL register offsets (verified vs Panthor / kbase) */
#define MALI_GPU_ID              0x0000
#define MALI_L2_FEATURES         0x0004
#define MALI_TILER_FEATURES      0x0008
#define MALI_MEM_FEATURES        0x000C
#define MALI_MMU_FEATURES        0x0010
#define MALI_SHADER_PRESENT_LO   0x0100
#define MALI_SHADER_PRESENT_HI   0x0104
#define MALI_TILER_PRESENT_LO    0x0110
#define MALI_TILER_PRESENT_HI    0x0114
#define MALI_L2_PRESENT_LO       0x0120
#define MALI_L2_PRESENT_HI       0x0124

typedef struct _ZUMAMALI_GPU_INFO {
    ULONG     StructSize;
    ULONG     MmioMapped;
    ULONG     MmioSize;
    ULONG     IrqCount;
    ULONG     GpuId;
    ULONG     L2Features;
    ULONG     TilerFeatures;
    ULONG     MemFeatures;
    ULONG     MmuFeatures;
    ULONG     Reserved;
    ULONGLONG ShaderPresent;
    ULONGLONG TilerPresent;
    ULONGLONG L2Present;
} ZUMAMALI_GPU_INFO, *PZUMAMALI_GPU_INFO;

typedef struct _DEVICE_CONTEXT {
    PUCHAR            MmioBase;
    ULONG             MmioSize;
    ULONG             IrqCount;
    ZUMAMALI_GPU_INFO Info;
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;

WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, ZumaMaliGetContext)

DRIVER_INITIALIZE                  DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD          ZumaMaliEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE    ZumaMaliEvtDevicePrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE    ZumaMaliEvtDeviceReleaseHardware;
EVT_WDF_IO_QUEUE_IO_DEVICE_CONTROL ZumaMaliEvtIoDeviceControl;

static
VOID
ZumaMaliSaveRegistryInfo(
    _In_ PDEVICE_CONTEXT Ctx
    )
{
    WDFKEY   Key = NULL;
    NTSTATUS Status;

    UNICODE_STRING ValGpuId         = RTL_CONSTANT_STRING(L"GpuId");
    UNICODE_STRING ValL2Features    = RTL_CONSTANT_STRING(L"L2Features");
    UNICODE_STRING ValTilerFeatures = RTL_CONSTANT_STRING(L"TilerFeatures");
    UNICODE_STRING ValMemFeatures   = RTL_CONSTANT_STRING(L"MemFeatures");
    UNICODE_STRING ValMmuFeatures   = RTL_CONSTANT_STRING(L"MmuFeatures");
    UNICODE_STRING ValShaderLo      = RTL_CONSTANT_STRING(L"ShaderPresentLo");
    UNICODE_STRING ValShaderHi      = RTL_CONSTANT_STRING(L"ShaderPresentHi");
    UNICODE_STRING ValTilerLo       = RTL_CONSTANT_STRING(L"TilerPresentLo");
    UNICODE_STRING ValTilerHi       = RTL_CONSTANT_STRING(L"TilerPresentHi");
    UNICODE_STRING ValL2Lo          = RTL_CONSTANT_STRING(L"L2PresentLo");
    UNICODE_STRING ValL2Hi          = RTL_CONSTANT_STRING(L"L2PresentHi");
    UNICODE_STRING ValIrqCount      = RTL_CONSTANT_STRING(L"IrqCount");
    UNICODE_STRING ValMmioSize      = RTL_CONSTANT_STRING(L"MmioSize");

    Status = WdfDriverOpenParametersRegistryKey(
        WdfGetDriver(),
        KEY_WRITE,
        WDF_NO_OBJECT_ATTRIBUTES,
        &Key
        );
    if (!NT_SUCCESS(Status)) {
        return;
    }

    (VOID)WdfRegistryAssignULong(Key, &ValGpuId, Ctx->Info.GpuId);
    (VOID)WdfRegistryAssignULong(Key, &ValL2Features, Ctx->Info.L2Features);
    (VOID)WdfRegistryAssignULong(Key, &ValTilerFeatures, Ctx->Info.TilerFeatures);
    (VOID)WdfRegistryAssignULong(Key, &ValMemFeatures, Ctx->Info.MemFeatures);
    (VOID)WdfRegistryAssignULong(Key, &ValMmuFeatures, Ctx->Info.MmuFeatures);
    (VOID)WdfRegistryAssignULong(Key, &ValShaderLo, (ULONG)(Ctx->Info.ShaderPresent & 0xFFFFFFFFULL));
    (VOID)WdfRegistryAssignULong(Key, &ValShaderHi, (ULONG)(Ctx->Info.ShaderPresent >> 32));
    (VOID)WdfRegistryAssignULong(Key, &ValTilerLo, (ULONG)(Ctx->Info.TilerPresent & 0xFFFFFFFFULL));
    (VOID)WdfRegistryAssignULong(Key, &ValTilerHi, (ULONG)(Ctx->Info.TilerPresent >> 32));
    (VOID)WdfRegistryAssignULong(Key, &ValL2Lo, (ULONG)(Ctx->Info.L2Present & 0xFFFFFFFFULL));
    (VOID)WdfRegistryAssignULong(Key, &ValL2Hi, (ULONG)(Ctx->Info.L2Present >> 32));
    (VOID)WdfRegistryAssignULong(Key, &ValIrqCount, Ctx->IrqCount);
    (VOID)WdfRegistryAssignULong(Key, &ValMmioSize, Ctx->MmioSize);

    WdfRegistryClose(Key);
}

NTSTATUS
ZumaMaliEvtDevicePrepareHardware(
    _In_ WDFDEVICE    Device,
    _In_ WDFCMRESLIST ResourcesRaw,
    _In_ WDFCMRESLIST ResourcesTranslated
    )
{
    PDEVICE_CONTEXT                   Ctx = ZumaMaliGetContext(Device);
    ULONG                             Count;
    ULONG                             i;
    PCM_PARTIAL_RESOURCE_DESCRIPTOR   Desc;

    UNREFERENCED_PARAMETER(ResourcesRaw);

    RtlZeroMemory(&Ctx->Info, sizeof(Ctx->Info));
    Ctx->Info.StructSize = sizeof(Ctx->Info);
    Ctx->MmioBase        = NULL;
    Ctx->MmioSize        = 0;
    Ctx->IrqCount        = 0;

    Count = WdfCmResourceListGetCount(ResourcesTranslated);
    for (i = 0; i < Count; i++) {
        Desc = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        if (Desc == NULL) {
            continue;
        }

        if (Desc->Type == CmResourceTypeMemory && Ctx->MmioBase == NULL) {
            SIZE_T Length = (SIZE_T)Desc->u.Memory.Length;
            PVOID  Mapped = MmMapIoSpaceEx(
                Desc->u.Memory.Start,
                Length,
                PAGE_READWRITE | PAGE_NOCACHE
                );
            if (Mapped != NULL) {
                Ctx->MmioBase = (PUCHAR)Mapped;
                Ctx->MmioSize = (ULONG)Length;
            }
        } else if (Desc->Type == CmResourceTypeInterrupt) {
            Ctx->IrqCount++;
        }
    }

    Ctx->Info.IrqCount = Ctx->IrqCount;
    Ctx->Info.MmioSize = Ctx->MmioSize;

    if (Ctx->MmioBase != NULL && Ctx->MmioSize >= 0x1000) {
        ULONG Lo, Hi;

        Ctx->Info.MmioMapped    = 1;
        Ctx->Info.GpuId         = READ_REGISTER_ULONG((PULONG)(Ctx->MmioBase + MALI_GPU_ID));
        Ctx->Info.L2Features    = READ_REGISTER_ULONG((PULONG)(Ctx->MmioBase + MALI_L2_FEATURES));
        Ctx->Info.TilerFeatures = READ_REGISTER_ULONG((PULONG)(Ctx->MmioBase + MALI_TILER_FEATURES));
        Ctx->Info.MemFeatures   = READ_REGISTER_ULONG((PULONG)(Ctx->MmioBase + MALI_MEM_FEATURES));
        Ctx->Info.MmuFeatures   = READ_REGISTER_ULONG((PULONG)(Ctx->MmioBase + MALI_MMU_FEATURES));

        Lo = READ_REGISTER_ULONG((PULONG)(Ctx->MmioBase + MALI_SHADER_PRESENT_LO));
        Hi = READ_REGISTER_ULONG((PULONG)(Ctx->MmioBase + MALI_SHADER_PRESENT_HI));
        Ctx->Info.ShaderPresent = ((ULONGLONG)Hi << 32) | Lo;

        Lo = READ_REGISTER_ULONG((PULONG)(Ctx->MmioBase + MALI_TILER_PRESENT_LO));
        Hi = READ_REGISTER_ULONG((PULONG)(Ctx->MmioBase + MALI_TILER_PRESENT_HI));
        Ctx->Info.TilerPresent = ((ULONGLONG)Hi << 32) | Lo;

        Lo = READ_REGISTER_ULONG((PULONG)(Ctx->MmioBase + MALI_L2_PRESENT_LO));
        Hi = READ_REGISTER_ULONG((PULONG)(Ctx->MmioBase + MALI_L2_PRESENT_HI));
        Ctx->Info.L2Present = ((ULONGLONG)Hi << 32) | Lo;
    }

    ZumaMaliSaveRegistryInfo(Ctx);
    return STATUS_SUCCESS;
}

NTSTATUS
ZumaMaliEvtDeviceReleaseHardware(
    _In_ WDFDEVICE    Device,
    _In_ WDFCMRESLIST ResourcesTranslated
    )
{
    PDEVICE_CONTEXT Ctx = ZumaMaliGetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);

    if (Ctx->MmioBase != NULL) {
        MmUnmapIoSpace(Ctx->MmioBase, Ctx->MmioSize);
        Ctx->MmioBase = NULL;
        Ctx->MmioSize = 0;
    }

    return STATUS_SUCCESS;
}

VOID
ZumaMaliEvtIoDeviceControl(
    _In_ WDFQUEUE   Queue,
    _In_ WDFREQUEST Request,
    _In_ size_t     OutputBufferLength,
    _In_ size_t     InputBufferLength,
    _In_ ULONG      IoControlCode
    )
{
    WDFDEVICE          Device = WdfIoQueueGetDevice(Queue);
    PDEVICE_CONTEXT    Ctx    = ZumaMaliGetContext(Device);
    NTSTATUS           Status = STATUS_INVALID_DEVICE_REQUEST;
    SIZE_T             Bytes  = 0;
    PZUMAMALI_GPU_INFO OutBuf = NULL;

    UNREFERENCED_PARAMETER(InputBufferLength);

    if (IoControlCode == IOCTL_ZUMAMALI_GET_INFO) {
        if (OutputBufferLength < sizeof(ZUMAMALI_GPU_INFO)) {
            Status = STATUS_BUFFER_TOO_SMALL;
        } else {
            Status = WdfRequestRetrieveOutputBuffer(
                Request,
                sizeof(ZUMAMALI_GPU_INFO),
                (PVOID *)&OutBuf,
                NULL
                );
            if (NT_SUCCESS(Status)) {
                RtlCopyMemory(OutBuf, &Ctx->Info, sizeof(ZUMAMALI_GPU_INFO));
                Bytes = sizeof(ZUMAMALI_GPU_INFO);
            }
        }
    }

    WdfRequestCompleteWithInformation(Request, Status, Bytes);
}

NTSTATUS
ZumaMaliEvtDeviceAdd(
    _In_    WDFDRIVER       Driver,
    _Inout_ PWDFDEVICE_INIT DeviceInit
    )
{
    NTSTATUS                     Status;
    WDFDEVICE                    Device;
    WDF_PNPPOWER_EVENT_CALLBACKS PnpCallbacks;
    WDF_OBJECT_ATTRIBUTES        Attributes;
    WDF_IO_QUEUE_CONFIG          QueueConfig;
    WDFQUEUE                     Queue;

    UNICODE_STRING SymLink = RTL_CONSTANT_STRING(L"\\DosDevices\\ZumaMali");

    UNREFERENCED_PARAMETER(Driver);

    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&PnpCallbacks);
    PnpCallbacks.EvtDevicePrepareHardware = ZumaMaliEvtDevicePrepareHardware;
    PnpCallbacks.EvtDeviceReleaseHardware = ZumaMaliEvtDeviceReleaseHardware;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &PnpCallbacks);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&Attributes, DEVICE_CONTEXT);

    Status = WdfDeviceCreate(&DeviceInit, &Attributes, &Device);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    Status = WdfDeviceCreateSymbolicLink(Device, &SymLink);
    if (!NT_SUCCESS(Status)) {
        return Status;
    }

    WDF_IO_QUEUE_CONFIG_INIT_DEFAULT_QUEUE(&QueueConfig, WdfIoQueueDispatchParallel);
    QueueConfig.EvtIoDeviceControl = ZumaMaliEvtIoDeviceControl;

    Status = WdfIoQueueCreate(Device, &QueueConfig, WDF_NO_OBJECT_ATTRIBUTES, &Queue);
    return Status;
}

NTSTATUS
DriverEntry(
    _In_ PDRIVER_OBJECT  DriverObject,
    _In_ PUNICODE_STRING RegistryPath
    )
{
    WDF_DRIVER_CONFIG Config;

    WDF_DRIVER_CONFIG_INIT(&Config, ZumaMaliEvtDeviceAdd);
    return WdfDriverCreate(
        DriverObject,
        RegistryPath,
        WDF_NO_OBJECT_ATTRIBUTES,
        &Config,
        WDF_NO_HANDLE
        );
}
