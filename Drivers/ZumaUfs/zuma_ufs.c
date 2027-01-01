/*
 * ZumaUfs: Minimal, STRICTLY READ-ONLY UFSHCI Storport Miniport Driver
 * for Google Pixel 8 (shiba / Tensor G3 zuma, UFS @ 0x13200000).
 *
 * Design principles (v1):
 *   1. Strictly READ-ONLY: all WRITE/UNMAP/FORMAT/MODE_SELECT commands return
 *      CHECK CONDITION / DATA PROTECT (0x07 / 0x27 / 0x00) so Android/UFS
 *      partitions can never be corrupted.
 *   2. Non-destructive link adoption: relies on ABL's already-initialized
 *      HS-Gear UFS link. Does NOT clear HCE, does NOT reset UniPro/PHY, and
 *      does NOT alter clocks or power domains.
 *   3. Bounded polling on UTRLDBR/IS: works reliably before wiring GIC SPI
 *      interrupt routing in ACPI DSDT.
 *
 * SPDX-License-Identifier: MIT
 */

#include <ntddk.h>
#include <storport.h>
#if defined(_M_ARM64)
#include <arm64intr.h>
#endif

/* ---- Tensor G3 (zuma) UFS physical map ---- */
#define ZUMA_UFS_HCI_PHYS         0x13200000ULL
#define ZUMA_UFS_HCI_SIZE         0x00002000UL

/* ---- Standard UFSHCI register offsets ---- */
#define UFSHCI_REG_CAP            0x00U
#define UFSHCI_REG_VER            0x08U
#define UFSHCI_REG_IS             0x20U
#define UFSHCI_REG_IE             0x24U
#define UFSHCI_REG_HCS            0x30U
#define UFSHCI_REG_HCE            0x34U
#define UFSHCI_REG_UTRLBA         0x50U
#define UFSHCI_REG_UTRLBAU        0x54U
#define UFSHCI_REG_UTRLDBR        0x58U
#define UFSHCI_REG_UTRLCLR        0x5CU
#define UFSHCI_REG_UTRLRSR        0x60U
#define UFSHCI_REG_UTMRLBA        0x70U
#define UFSHCI_REG_UTMRLBAU       0x74U
#define UFSHCI_REG_UTMRLRSR       0x80U

/* Samsung Exynos/Tensor vendor HCI register (vs_hci @ 0x1100) */
#define EXYNOS_UFS_VS_NEXUS_TYPE  0x1140U

#define UFSHCI_HCS_DP             (1U << 0)
#define UFSHCI_HCS_UTRLRDY        (1U << 1)
#define UFSHCI_HCS_UTMRLRDY       (1U << 2)
#define UFSHCI_HCE_ENABLE         (1U << 0)
#define UFSHCI_IS_UTRCS           (1U << 0)
#define UFSHCI_IS_ERROR_MASK      ((1U << 7) | (1U << 8) | (1U << 9) | (1U << 11) | (1U << 16) | (1U << 17))

/* ---- UFSHCI descriptor & UPIU definitions ---- */
#define UFS_SLOT_COUNT            1U
#define UFS_MAX_LUNS              8U
#define UFS_MAX_PRDT_ENTRIES      128U
#define UFS_MAX_TRANSFER_BYTES    (8U * 1024U)
#define UFS_PRDT_MAX_CHUNK        (256U * 1024U)

#define UPIU_TX_COMMAND           0x01U
#define UPIU_TX_RESPONSE          0x21U
#define UPIU_CMD_FLAGS_READ       0x40U
#define UPIU_CMD_FLAGS_NONE       0x00U

#define UFS_UTRD_CT_UFS_STORAGE   ((1U << 28) | (1U << 24))  /* CT=1 (UFS storage) | I=1 interrupt */
#define UFS_UTRD_DD_NONE          (0U << 25)
#define UFS_UTRD_DD_FROM_DEVICE   (2U << 25)

#define UFS_OCS_SUCCESS           0x00U
#define UFS_OCS_INVALID_VALUE     0x0FU

#define UFS_UPIU_RESP_SUCCESS     0x00U
#define UFS_UPIU_RESP_FAILURE     0x01U

#define UFS_POLL_TIMEOUT_US       500000U  /* 500 ms */
#define UFS_POLL_STEP_US          10U

#define ZUMA_UFS_TAG              'sUfZ'

#define ZU_LOG(fmt, ...) \
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL, "ZumaUfs: " fmt "\n", ##__VA_ARGS__)

#pragma pack(push, 1)

/* 32-byte UFS Transfer Request Descriptor (UTRD) */
typedef struct _UFSHCI_UTRD {
    ULONG   Dw0;            /* CT, DD, I */
    ULONG   Dw1;            /* Reserved */
    ULONG   Dw2;            /* OCS */
    ULONG   Dw3;            /* Reserved */
    ULONG   Ucba;           /* Command Descriptor Base Address (low, 128B aligned) */
    ULONG   Ucbau;          /* Command Descriptor Base Address (high) */
    USHORT  RespLength;     /* Response UPIU Length (in DWORDs)  [spec: DW6 low] */
    USHORT  RespOffset;     /* Response UPIU Offset (in DWORDs)  [spec: DW6 high] */
    USHORT  PrdtLength;     /* PRDT Entry Count                  [spec: DW7 low] */
    USHORT  PrdtOffset;     /* PRDT Offset (in DWORDs)           [spec: DW7 high] */
} UFSHCI_UTRD;

/* 16-byte Physical Region Description Table (PRDT) entry */
typedef struct _UFSHCI_PRDT_ENTRY {
    ULONG   BaseAddr;       /* 4-byte aligned physical address (low) */
    ULONG   BaseAddrUpper;  /* high */
    ULONG   Reserved;
    ULONG   ByteCount;      /* (byte count - 1), max 256 KB per entry */
} UFSHCI_PRDT_ENTRY;

/* 32-byte Command UPIU */
typedef struct _UFS_CMD_UPIU {
    UCHAR   TransactionType;
    UCHAR   Flags;
    UCHAR   Lun;
    UCHAR   TaskTag;
    UCHAR   CmdSetType;
    UCHAR   Reserved1[3];
    UCHAR   EhsLength;
    UCHAR   Reserved2;
    UCHAR   DataSegLenHi;
    UCHAR   DataSegLenLo;
    UCHAR   ExpectedDataLen[4]; /* Big-endian */
    UCHAR   Cdb[16];
} UFS_CMD_UPIU;

/* 512-byte Response UPIU (32-byte header + sense data buffer) */
typedef struct _UFS_RESP_UPIU {
    UCHAR   TransactionType;
    UCHAR   Flags;
    UCHAR   Lun;
    UCHAR   TaskTag;
    UCHAR   CmdSetType;
    UCHAR   Response;
    UCHAR   Status;         /* SCSI status */
    UCHAR   Reserved1;
    UCHAR   EhsLength;
    UCHAR   DeviceInfo;
    UCHAR   DataSegLenHi;
    UCHAR   DataSegLenLo;
    UCHAR   ResidualCount[4];   /* Big-endian */
    UCHAR   Reserved2[16];
    UCHAR   SenseLenHi;
    UCHAR   SenseLenLo;
    UCHAR   SenseData[18];
    UCHAR   Pad[512 - 52];
} UFS_RESP_UPIU;

/* Single 4 KB-aligned Command Descriptor (UCD), gs101/zuma PRDT_BYTE_GRAN layout:
 * 512B command UPIU @ 0, 512B response UPIU @ 512, PRDT @ 1024. */
typedef struct _UFS_UCD {
    UFS_CMD_UPIU        Cmd;                    /* 0x000 (32 bytes used) */
    UCHAR               Pad0[0x200 - 0x20];     /* 0x020..0x1FF */
    UFS_RESP_UPIU       Resp;                   /* 0x200 (512 bytes) */
    UFSHCI_PRDT_ENTRY   Prdt[UFS_MAX_PRDT_ENTRIES]; /* 0x400 (2048 bytes) */
} UFS_UCD;

#pragma pack(pop)

C_ASSERT(sizeof(UFSHCI_UTRD) == 32);
C_ASSERT(sizeof(UFSHCI_PRDT_ENTRY) == 16);
C_ASSERT(sizeof(UFS_CMD_UPIU) == 32);
C_ASSERT(sizeof(UFS_RESP_UPIU) == 512);
C_ASSERT(FIELD_OFFSET(UFS_UCD, Resp) == 0x200);
C_ASSERT(FIELD_OFFSET(UFS_UCD, Prdt) == 0x400);

typedef struct _ZUMA_UFS_EXT {
    PUCHAR                  HciBase;
    ULONG                   HciLength;
    BOOLEAN                 HwReady;

    ULONG                   Cap;
    ULONG                   Ver;
    ULONG                   Hcs;
    ULONG                   Hce;
    ULONG                   LastIs;
    ULONG                   TaskTag;

    /* Contiguous DMA allocations (non-cached) */
    PVOID                   DmaVa;
    STOR_PHYSICAL_ADDRESS   DmaPa;
    ULONG                   DmaSize;

    UFSHCI_UTRD            *Utrl;
    STOR_PHYSICAL_ADDRESS   UtrlPa;
    UFS_UCD                *Ucd;
    STOR_PHYSICAL_ADDRESS   UcdPa;
    PVOID                   BounceVa;
    STOR_PHYSICAL_ADDRESS   BouncePa;

    /* Telemetry */
    ULONG                   ReadsOk;
    ULONG                   ReadErrors;
    ULONG                   WritesBlocked;
    ULONG                   CmdCount;
    ULONG                   LastOp;
    ULONG                   LastLun;
    ULONG                   LastOcs;
    ULONG                   LastResp;
    ULONG                   LastScsi;
    ULONG                   LastDbr;
    ULONG                   LastSrbStatus;
    ULONG                   InitUtrlBa;
    ULONG                   InitUtrlBaU;
    ULONG                   InitUtrlRsr;
    ULONG                   InitUtrlDbr;
    ULONG                   InitAh8;
    ULONG                   DmaPaHi;
    ULONG                   UtrlBaRb;
    ULONG                   UtrlBaURb;
    ULONG                   UtrlRsrRb;
    ULONG                   UtrlDbrRb;
    BOOLEAN                 UsedMmMap;
    PVOID                   WorkItem;
    LONG                    FlushQueued;
} ZUMA_UFS_EXT, *PZUMA_UFS_EXT;

static VOID
UfsRegSetDword(_In_ PCWSTR Name, _In_ ULONG Value)
{
    UNICODE_STRING KeyPath;
    UNICODE_STRING ValName;
    OBJECT_ATTRIBUTES Oa;
    HANDLE KeyHandle = NULL;
    ULONG Disp = 0;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL) {
        return;
    }

    RtlInitUnicodeString(&KeyPath, L"\\Registry\\Machine\\SYSTEM\\CurrentControlSet\\Services\\ZumaUfs\\Parameters");
    InitializeObjectAttributes(&Oa, &KeyPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
    if (!NT_SUCCESS(ZwCreateKey(&KeyHandle, KEY_SET_VALUE, &Oa, 0, NULL, REG_OPTION_NON_VOLATILE, &Disp))) {
        return;
    }
    RtlInitUnicodeString(&ValName, Name);
    ZwSetValueKey(KeyHandle, &ValName, 0, REG_DWORD, &Value, sizeof(Value));
    ZwClose(KeyHandle);
}

static VOID
UfsFlushTelemetry(_In_ PZUMA_UFS_EXT Ext)
{
    UfsRegSetDword(L"CmdCount", Ext->CmdCount);
    UfsRegSetDword(L"LastOp", Ext->LastOp);
    UfsRegSetDword(L"LastLun", Ext->LastLun);
    UfsRegSetDword(L"LastIs", Ext->LastIs);
    UfsRegSetDword(L"LastDbr", Ext->LastDbr);
    UfsRegSetDword(L"LastOcs", Ext->LastOcs);
    UfsRegSetDword(L"LastResp", Ext->LastResp);
    UfsRegSetDword(L"LastScsi", Ext->LastScsi);
    UfsRegSetDword(L"LastSrbStatus", Ext->LastSrbStatus);
    UfsRegSetDword(L"ReadsOk", Ext->ReadsOk);
    UfsRegSetDword(L"ReadErrors", Ext->ReadErrors);
    UfsRegSetDword(L"WritesBlocked", Ext->WritesBlocked);
    UfsRegSetDword(L"InitUtrlBa", Ext->InitUtrlBa);
    UfsRegSetDword(L"InitUtrlBaU", Ext->InitUtrlBaU);
    UfsRegSetDword(L"InitUtrlRsr", Ext->InitUtrlRsr);
    UfsRegSetDword(L"InitUtrlDbr", Ext->InitUtrlDbr);
    UfsRegSetDword(L"InitAh8", Ext->InitAh8);
    UfsRegSetDword(L"DmaPaHi", Ext->DmaPaHi);
    UfsRegSetDword(L"UtrlBaRb", Ext->UtrlBaRb);
    UfsRegSetDword(L"UtrlBaURb", Ext->UtrlBaURb);
    UfsRegSetDword(L"UtrlRsrRb", Ext->UtrlRsrRb);
    UfsRegSetDword(L"UtrlDbrRb", Ext->UtrlDbrRb);
}

static VOID
UfsTelemetryWorker(
    _In_     PVOID HwDeviceExtension,
    _In_opt_ PVOID Context,
    _In_     PVOID Worker)
{
    PZUMA_UFS_EXT Ext = (PZUMA_UFS_EXT)HwDeviceExtension;
    UNREFERENCED_PARAMETER(Context);
    UNREFERENCED_PARAMETER(Worker);
    UfsFlushTelemetry(Ext);
    InterlockedExchange(&Ext->FlushQueued, 0);
}

static VOID
UfsScheduleTelemetry(_In_ PZUMA_UFS_EXT Ext)
{
    if (Ext->WorkItem != NULL && InterlockedCompareExchange(&Ext->FlushQueued, 1, 0) == 0) {
        StorPortQueueWorkItem(Ext, UfsTelemetryWorker, Ext->WorkItem, NULL);
    }
}

/* ---- MMIO helpers ---- */
static __inline ULONG
UfsRead32(_In_ PZUMA_UFS_EXT Ext, _In_ ULONG Offset)
{
    return StorPortReadRegisterUlong(Ext, (PULONG)(Ext->HciBase + Offset));
}

static __inline VOID
UfsWrite32(_In_ PZUMA_UFS_EXT Ext, _In_ ULONG Offset, _In_ ULONG Value)
{
    StorPortWriteRegisterUlong(Ext, (PULONG)(Ext->HciBase + Offset), Value);
}

static __forceinline VOID
UfsDmaBarrier(VOID)
{
#if defined(_M_ARM64)
    __dsb(_ARM64_BARRIER_SY);
#else
    UfsDmaBarrier();
#endif
}

static BOOLEAN
UfsUicCommand(
    _In_  PZUMA_UFS_EXT Ext,
    _In_  ULONG Opcode,
    _In_  ULONG Arg1,
    _In_  ULONG Arg2,
    _In_  ULONG Arg3,
    _Out_ PULONG OutArg2,
    _Out_ PULONG OutArg3)
{
    ULONG W = 0;
    UfsWrite32(Ext, UFSHCI_REG_IS, (1U << 10));
    UfsWrite32(Ext, 0x94U, Arg1);
    UfsWrite32(Ext, 0x98U, Arg2);
    UfsWrite32(Ext, 0x9CU, Arg3);
    UfsDmaBarrier();
    UfsWrite32(Ext, 0x90U, Opcode);
    while (((UfsRead32(Ext, UFSHCI_REG_IS) & (1U << 10)) == 0U) && W < 50000U) {
        StorPortStallExecution(1);
        W++;
    }
    if (OutArg2 != NULL) { *OutArg2 = UfsRead32(Ext, 0x98U); }
    if (OutArg3 != NULL) { *OutArg3 = UfsRead32(Ext, 0x9CU); }
    UfsWrite32(Ext, UFSHCI_REG_IS, (1U << 10));
    return (W < 50000U);
}

static __inline VOID
UfsZeroUncached(_Out_writes_bytes_(Length) PVOID Dest, _In_ ULONG Length)
{
    volatile ULONG *Ptr = (volatile ULONG *)Dest;
    ULONG Words = Length / 4U;
    ULONG i;
    for (i = 0; i < Words; i++) {
        Ptr[i] = 0U;
    }
    if ((Length & 3U) != 0U) {
        volatile UCHAR *B = (volatile UCHAR *)(Ptr + Words);
        for (i = 0; i < (Length & 3U); i++) {
            B[i] = 0U;
        }
    }
}

static __inline VOID
UfsCopyToUncached(_Out_writes_bytes_(Length) PVOID Dest, _In_reads_bytes_(Length) const VOID *Src, _In_ ULONG Length)
{
    volatile UCHAR *D = (volatile UCHAR *)Dest;
    const UCHAR *S = (const UCHAR *)Src;
    ULONG i;
    for (i = 0; i < Length; i++) {
        D[i] = S[i];
    }
}

static __inline VOID
WriteBe32(_Out_writes_(4) PUCHAR Dst, _In_ ULONG Value)
{
    Dst[0] = (UCHAR)((Value >> 24) & 0xFF);
    Dst[1] = (UCHAR)((Value >> 16) & 0xFF);
    Dst[2] = (UCHAR)((Value >> 8) & 0xFF);
    Dst[3] = (UCHAR)(Value & 0xFF);
}

static __inline BOOLEAN
UfsIsWriteLikeOpcode(_In_ UCHAR Op)
{
    switch (Op) {
    case 0x0A: /* WRITE(6) */
    case 0x2A: /* WRITE(10) */
    case 0x2E: /* WRITE AND VERIFY(10) */
    case 0x8A: /* WRITE(16) */
    case 0xAA: /* WRITE(12) */
    case 0x41: /* WRITE SAME(10) */
    case 0x93: /* WRITE SAME(16) */
    case 0x42: /* UNMAP */
    case 0x04: /* FORMAT UNIT */
    case 0x15: /* MODE SELECT(6) */
    case 0x55: /* MODE SELECT(10) */
    case 0x3B: /* WRITE BUFFER */
    case 0x8E: /* WRITE AND VERIFY(16) */
        return TRUE;
    default:
        return FALSE;
    }
}

static VOID
UfsSetSenseData(
    _Inout_ PSCSI_REQUEST_BLOCK Srb,
    _In_    UCHAR SenseKey,
    _In_    UCHAR Asc,
    _In_    UCHAR Ascq)
{
    PUCHAR Sense = (PUCHAR)Srb->SenseInfoBuffer;
    Srb->ScsiStatus = SCSISTAT_CHECK_CONDITION;
    if (Sense != NULL && Srb->SenseInfoBufferLength >= 14) {
        RtlZeroMemory(Sense, Srb->SenseInfoBufferLength);
        Sense[0] = 0x70;
        Sense[2] = SenseKey;
        Sense[7] = 10;
        Sense[12] = Asc;
        Sense[13] = Ascq;
        Srb->SrbStatus = SRB_STATUS_ERROR | SRB_STATUS_AUTOSENSE_VALID;
    } else {
        Srb->SrbStatus = SRB_STATUS_ERROR;
    }
}

static BOOLEAN
UfsWaitSlotComplete(_In_ PZUMA_UFS_EXT Ext, _Out_ PULONG OutIs)
{
    ULONG Elapsed = 0;
    while (Elapsed < UFS_POLL_TIMEOUT_US) {
        ULONG Dbr = UfsRead32(Ext, UFSHCI_REG_UTRLDBR);
        ULONG Is = UfsRead32(Ext, UFSHCI_REG_IS);
        if ((Dbr & 1U) == 0U) {
            if (Is != 0U) {
                UfsWrite32(Ext, UFSHCI_REG_IS, Is);
            }
            *OutIs = Is;
            return TRUE;
        }
        if ((Is & UFSHCI_IS_ERROR_MASK) != 0U) {
            UfsWrite32(Ext, UFSHCI_REG_IS, Is);
            *OutIs = Is;
            return FALSE;
        }
        StorPortStallExecution(UFS_POLL_STEP_US);
        Elapsed += UFS_POLL_STEP_US;
    }
    *OutIs = UfsRead32(Ext, UFSHCI_REG_IS);
    return FALSE;
}

/*
 * Issue a single read-only / non-data SCSI command over UFSHCI slot 0.
 * For simplicity and guaranteed DMA alignment on all ARM64 buffers, data-in
 * transfers use Ext->BounceVa/BouncePa (non-cached contiguous RAM, 512 KB).
 */
static BOOLEAN
UfsExecuteReadOnlyCommand(
    _In_    PZUMA_UFS_EXT       Ext,
    _Inout_ PSCSI_REQUEST_BLOCK Srb)
{
    UFSHCI_UTRD *Utrd = Ext->Utrl;
    UFS_UCD *Ucd = Ext->Ucd;
    BOOLEAN DataIn = ((Srb->SrbFlags & SRB_FLAGS_DATA_IN) != 0) &&
                     (Srb->DataBuffer != NULL) &&
                     (Srb->DataTransferLength > 0);
    ULONG XferLen = DataIn ? Srb->DataTransferLength : 0;
    ULONG PrdtCount = 0;
    ULONG Is = 0;
    ULONG Ocs;
    UCHAR Tag;

    if (XferLen > UFS_MAX_TRANSFER_BYTES) {
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        return FALSE;
    }

    if ((UfsRead32(Ext, UFSHCI_REG_UTRLDBR) & 1U) != 0U) {
        Srb->SrbStatus = SRB_STATUS_BUSY;
        return FALSE;
    }

    UfsZeroUncached(Ucd, sizeof(*Ucd));
    UfsZeroUncached(Utrd, sizeof(*Utrd));

    Tag = (UCHAR)((++Ext->TaskTag) & 0xFFU);

    Ucd->Cmd.TransactionType = UPIU_TX_COMMAND;
    Ucd->Cmd.Flags = DataIn ? UPIU_CMD_FLAGS_READ : UPIU_CMD_FLAGS_NONE;
    Ucd->Cmd.Lun = Srb->Lun;
    Ucd->Cmd.TaskTag = Tag;
    Ucd->Cmd.CmdSetType = 0x00; /* SCSI */
    WriteBe32(Ucd->Cmd.ExpectedDataLen, XferLen);
    if (Srb->CdbLength > 0) {
        ULONG CopyLen = (Srb->CdbLength <= 16) ? Srb->CdbLength : 16;
        UfsCopyToUncached(Ucd->Cmd.Cdb, Srb->Cdb, CopyLen);
    }

    if (DataIn) {
        ULONG Offset = 0;
        UfsZeroUncached(Ext->BounceVa, XferLen);
        while (Offset < XferLen && PrdtCount < UFS_MAX_PRDT_ENTRIES) {
            ULONG Chunk = XferLen - Offset;
            ULONGLONG Pa;
            if (Chunk > UFS_PRDT_MAX_CHUNK) {
                Chunk = UFS_PRDT_MAX_CHUNK;
            }
            Pa = (ULONGLONG)Ext->BouncePa.QuadPart + Offset;
            Ucd->Prdt[PrdtCount].BaseAddr = (ULONG)(Pa & 0xFFFFFFFFULL);
            Ucd->Prdt[PrdtCount].BaseAddrUpper = (ULONG)(Pa >> 32);
            Ucd->Prdt[PrdtCount].Reserved = 0;
            Ucd->Prdt[PrdtCount].ByteCount = Chunk - 1U;
            Offset += Chunk;
            PrdtCount++;
        }
    }

    Utrd->Dw0 = UFS_UTRD_CT_UFS_STORAGE | (DataIn ? UFS_UTRD_DD_FROM_DEVICE : UFS_UTRD_DD_NONE);
    Utrd->Dw2 = UFS_OCS_INVALID_VALUE;
    Utrd->Ucba = (ULONG)(Ext->UcdPa.QuadPart & 0xFFFFFFFFULL);
    Utrd->Ucbau = (ULONG)(Ext->UcdPa.QuadPart >> 32);
    Utrd->RespLength = (USHORT)sizeof(UFS_RESP_UPIU);          /* bytes (PRDT_BYTE_GRAN) */
    Utrd->RespOffset = (USHORT)FIELD_OFFSET(UFS_UCD, Resp);    /* bytes */
    Utrd->PrdtLength = (USHORT)(PrdtCount * sizeof(UFSHCI_PRDT_ENTRY)); /* bytes */
    Utrd->PrdtOffset = (PrdtCount != 0U) ? (USHORT)FIELD_OFFSET(UFS_UCD, Prdt) : 0U; /* bytes */

    /* Ensure descriptor & UPIU writes are visible to the UFS DMA engine before ringing doorbell */
    UfsDmaBarrier();

    /* Samsung Exynos/Tensor requires UTRL_NEXUS_TYPE (vs_hci + 0x40) bit set for slot 0 */
    {
        ULONG Nexus = UfsRead32(Ext, EXYNOS_UFS_VS_NEXUS_TYPE);
        UfsWrite32(Ext, EXYNOS_UFS_VS_NEXUS_TYPE, Nexus | 1U);
        UfsDmaBarrier();
    }

    UfsWrite32(Ext, UFSHCI_REG_IS, UfsRead32(Ext, UFSHCI_REG_IS));
    UfsWrite32(Ext, UFSHCI_REG_UTRLDBR, 1U);

    if (!UfsWaitSlotComplete(Ext, &Is)) {
        Ext->LastIs = Is;
        Ext->LastDbr = UfsRead32(Ext, UFSHCI_REG_UTRLDBR);
        Ext->LastOcs = Utrd->Dw2;
        Ext->LastResp = Ucd->Resp.Response;
        Ext->LastScsi = Ucd->Resp.Status;
        Ext->ReadErrors++;
        ZU_LOG("cmd 0x%02x lun %u timeout/err IS=0x%08x DBR=0x%08x OCS=0x%08x",
               Srb->Cdb[0], Srb->Lun, Is, Ext->LastDbr, Utrd->Dw2);
        UfsWrite32(Ext, UFSHCI_REG_UTRLCLR, 1U);
        Srb->SrbStatus = SRB_STATUS_TIMEOUT;
        Ext->LastSrbStatus = Srb->SrbStatus;
        return FALSE;
    }

    UfsDmaBarrier();
    Ext->LastIs = Is;
    Ext->LastDbr = UfsRead32(Ext, UFSHCI_REG_UTRLDBR);
    Ocs = Utrd->Dw2 & 0xFFU;
    Ext->LastOcs = Utrd->Dw2;
    Ext->LastResp = Ucd->Resp.Response;
    Ext->LastScsi = Ucd->Resp.Status;

    if (Ocs != UFS_OCS_SUCCESS) {
        Ext->ReadErrors++;
        ZU_LOG("cmd 0x%02x lun %u OCS=0x%02x", Srb->Cdb[0], Srb->Lun, Ocs);
        Srb->SrbStatus = SRB_STATUS_ERROR;
        return FALSE;
    }

    if (Ucd->Resp.Response != UFS_UPIU_RESP_SUCCESS) {
        Ext->ReadErrors++;
        Srb->SrbStatus = SRB_STATUS_ERROR;
        return FALSE;
    }

    Srb->ScsiStatus = Ucd->Resp.Status;
    if (Ucd->Resp.Status == SCSISTAT_GOOD) {
        if (DataIn) {
            RtlCopyMemory(Srb->DataBuffer, Ext->BounceVa, XferLen);
        }
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        Ext->ReadsOk++;
        return TRUE;
    }

    if (Ucd->Resp.Status == SCSISTAT_CHECK_CONDITION &&
        Srb->SenseInfoBuffer != NULL &&
        Srb->SenseInfoBufferLength > 0) {
        ULONG SenseLen = ((ULONG)Ucd->Resp.SenseLenHi << 8) | Ucd->Resp.SenseLenLo;
        if (SenseLen > Srb->SenseInfoBufferLength) {
            SenseLen = Srb->SenseInfoBufferLength;
        }
        if (SenseLen > 18) {
            SenseLen = 18;
        }
        if (SenseLen > 0) {
            RtlCopyMemory(Srb->SenseInfoBuffer, Ucd->Resp.SenseData, SenseLen);
            Srb->SrbStatus = SRB_STATUS_ERROR | SRB_STATUS_AUTOSENSE_VALID;
            return TRUE;
        }
    }

    Srb->SrbStatus = SRB_STATUS_ERROR;
    return FALSE;
}

/* ---- Storport Miniport Callbacks ---- */

static ULONG
UfsHwFindAdapter(
    _In_    PVOID                           DeviceExtension,
    _In_    PVOID                           HwContext,
    _In_    PVOID                           BusInformation,
    _In_    PCHAR                           ArgumentString,
    _Inout_ PPORT_CONFIGURATION_INFORMATION ConfigInfo,
    _Out_   PBOOLEAN                        Again)
{
    PZUMA_UFS_EXT Ext = (PZUMA_UFS_EXT)DeviceExtension;
    STOR_PHYSICAL_ADDRESS PhysAddr;
    ULONG DmaOffsetUcd;
    ULONG DmaOffsetBounce;

    UNREFERENCED_PARAMETER(HwContext);
    UNREFERENCED_PARAMETER(BusInformation);
    UNREFERENCED_PARAMETER(ArgumentString);

    *Again = FALSE;
    RtlZeroMemory(Ext, sizeof(*Ext));

    ConfigInfo->MaximumTransferLength = UFS_MAX_TRANSFER_BYTES;
    ConfigInfo->NumberOfPhysicalBreaks = UFS_MAX_PRDT_ENTRIES;
    ConfigInfo->AlignmentMask = sizeof(ULONG) - 1U;
    ConfigInfo->NumberOfBuses = 1;
    ConfigInfo->MaximumNumberOfTargets = 2;
    ConfigInfo->MaximumNumberOfLogicalUnits = UFS_MAX_LUNS;
    if ((ConfigInfo->InitiatorBusId[0] <= 0) ||
        ((UCHAR)ConfigInfo->InitiatorBusId[0] >= ConfigInfo->MaximumNumberOfTargets)) {
        ConfigInfo->InitiatorBusId[0] = 1;
    }
    ConfigInfo->ScatterGather = TRUE;
    ConfigInfo->Master = TRUE;
    ConfigInfo->CachesData = FALSE;
    ConfigInfo->Dma64BitAddresses = 0;
    ConfigInfo->Dma32BitAddresses = TRUE;
    ConfigInfo->MapBuffers = STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;
    ConfigInfo->SynchronizationModel = StorSynchronizeHalfDuplex;
    ConfigInfo->InterruptSynchronizationMode = InterruptSupportNone;
    ConfigInfo->MaxNumberOfIO = 1;
    ConfigInfo->MaxIOsPerLun = 1;
    ConfigInfo->InitialLunQueueDepth = 1;
    UfsRegSetDword(L"Stage", 10);

    PhysAddr.QuadPart = (LONGLONG)ZUMA_UFS_HCI_PHYS;
    if (ConfigInfo->NumberOfAccessRanges > 0 && ConfigInfo->AccessRanges != NULL) {
        ACCESS_RANGE (*Ranges)[] = ConfigInfo->AccessRanges;
        if ((*Ranges)[0].RangeStart.QuadPart != 0) {
            PhysAddr = (*Ranges)[0].RangeStart;
        }
    }

    Ext->HciLength = ZUMA_UFS_HCI_SIZE;
    UfsRegSetDword(L"Stage", 1);
    UfsRegSetDword(L"PhysLo", (ULONG)(PhysAddr.QuadPart & 0xFFFFFFFFULL));
    Ext->HciBase = (PUCHAR)StorPortGetDeviceBase(
        Ext,
        ConfigInfo->AdapterInterfaceType,
        ConfigInfo->SystemIoBusNumber,
        PhysAddr,
        Ext->HciLength,
        FALSE);
    if (Ext->HciBase == NULL) {
        PHYSICAL_ADDRESS MapPa;
        MapPa.QuadPart = PhysAddr.QuadPart;
        Ext->HciBase = (PUCHAR)MmMapIoSpace(MapPa, Ext->HciLength, MmNonCached);
        Ext->UsedMmMap = (Ext->HciBase != NULL);
        UfsRegSetDword(L"UsedMmMap", Ext->UsedMmMap ? 1U : 2U);
    }
    if (Ext->HciBase == NULL) {
        UfsRegSetDword(L"Stage", 0xE1);
        ZU_LOG("StorPortGetDeviceBase/MmMapIoSpace failed for 0x%llx", (ULONGLONG)PhysAddr.QuadPart);
        return SP_RETURN_NOT_FOUND;
    }

    Ext->Cap = UfsRead32(Ext, UFSHCI_REG_CAP);
    Ext->Ver = UfsRead32(Ext, UFSHCI_REG_VER);
    Ext->Hcs = UfsRead32(Ext, UFSHCI_REG_HCS);
    Ext->Hce = UfsRead32(Ext, UFSHCI_REG_HCE);

    UfsRegSetDword(L"Stage", 2);
    UfsRegSetDword(L"Cap", Ext->Cap);
    UfsRegSetDword(L"Ver", Ext->Ver);
    UfsRegSetDword(L"Hcs", Ext->Hcs);
    UfsRegSetDword(L"Hce", Ext->Hce);
    UfsRegSetDword(L"InitAh8", UfsRead32(Ext, 0x18U));
    UfsRegSetDword(L"InitIs", UfsRead32(Ext, UFSHCI_REG_IS));
    UfsRegSetDword(L"InitIe", UfsRead32(Ext, UFSHCI_REG_IE));
    UfsRegSetDword(L"InitUtrlBa", UfsRead32(Ext, UFSHCI_REG_UTRLBA));
    UfsRegSetDword(L"InitUtrlBaU", UfsRead32(Ext, UFSHCI_REG_UTRLBAU));
    UfsRegSetDword(L"InitUtrlDbr", UfsRead32(Ext, UFSHCI_REG_UTRLDBR));
    UfsRegSetDword(L"InitUtrlRsr", UfsRead32(Ext, UFSHCI_REG_UTRLRSR));
    UfsRegSetDword(L"InitNexus", UfsRead32(Ext, EXYNOS_UFS_VS_NEXUS_TYPE));

    ZU_LOG("Found UFS @ 0x%llx: CAP=0x%08x VER=0x%08x HCS=0x%08x HCE=0x%08x",
           (ULONGLONG)PhysAddr.QuadPart, Ext->Cap, Ext->Ver, Ext->Hcs, Ext->Hce);

    if ((Ext->Hce & UFSHCI_HCE_ENABLE) == 0U || (Ext->Hcs & UFSHCI_HCS_DP) == 0U) {
        UfsRegSetDword(L"Stage", 0xE2);
        ZU_LOG("UFS link not active from bootloader (HCE=0x%08x HCS=0x%08x); aborting safely",
               Ext->Hce, Ext->Hcs);
        return SP_RETURN_ERROR;
    }

    /* Allocate 1024B UTRL + 4096B UCD + 512KB bounce buffer in one contiguous DMA block */
    DmaOffsetUcd = 4096U;
    DmaOffsetBounce = 8192U;
    Ext->DmaSize = DmaOffsetBounce + UFS_MAX_TRANSFER_BYTES;

    {
        static const ULONG Limits[5] = { 0xF0000000U, 0xE0000000U, 0xC0000000U, 0x80000000U, 0xFFFFFFFFU };
        ULONG Ti;
        for (Ti = 0; Ti < 5U; Ti++) {
            PHYSICAL_ADDRESS LoAddr;
            PHYSICAL_ADDRESS HiAddr;
            PHYSICAL_ADDRESS BoundAddr;
            LoAddr.QuadPart = 0;
            HiAddr.QuadPart = (LONGLONG)Limits[Ti];
            BoundAddr.QuadPart = 0;
            Ext->DmaVa = MmAllocateContiguousMemorySpecifyCache(Ext->DmaSize, LoAddr, HiAddr, BoundAddr, MmNonCached);
            if (Ext->DmaVa != NULL) {
                UfsRegSetDword(L"AllocHiLimit", Limits[Ti]);
                break;
            }
        }
        UfsRegSetDword(L"AllocMode", (Ext->DmaVa != NULL) ? 2U : 0xE302U);
    }
    if (Ext->DmaVa == NULL) {
        Ext->DmaVa = StorPortGetUncachedExtension(Ext, ConfigInfo, Ext->DmaSize);
        UfsRegSetDword(L"AllocMode", (Ext->DmaVa != NULL) ? 1U : 0xE301U);
    }
    UfsRegSetDword(L"AllocSt", (Ext->DmaVa != NULL) ? 0U : 0xE301U);
    if (Ext->DmaVa == NULL) {
        UfsRegSetDword(L"Stage", 0xE3);
        ZU_LOG("DMA alloc (%u) failed", Ext->DmaSize);
        return SP_RETURN_ERROR;
    }

    UfsZeroUncached(Ext->DmaVa, Ext->DmaSize);
    {
        PHYSICAL_ADDRESS Pa = MmGetPhysicalAddress(Ext->DmaVa);
        Ext->DmaPa.QuadPart = Pa.QuadPart;
    }
    UfsRegSetDword(L"DmaPaLo", (ULONG)(Ext->DmaPa.QuadPart & 0xFFFFFFFFULL));
    UfsRegSetDword(L"DmaPaHi", (ULONG)(Ext->DmaPa.QuadPart >> 32));
    if (Ext->DmaPa.QuadPart == 0) {
        UfsRegSetDword(L"Stage", 0xE4);
        ZU_LOG("StorPortGetPhysicalAddress returned 0");
        return SP_RETURN_ERROR;
    }

    if (Ext->WorkItem == NULL) {
        StorPortInitializeWorker(Ext, &Ext->WorkItem);
    }
    UfsRegSetDword(L"Stage", 3);
    UfsRegSetDword(L"DrvVer", 39U);

    Ext->Utrl = (UFSHCI_UTRD *)Ext->DmaVa;
    Ext->UtrlPa = Ext->DmaPa;
    Ext->Ucd = (UFS_UCD *)((PUCHAR)Ext->DmaVa + DmaOffsetUcd);
    Ext->UcdPa.QuadPart = Ext->DmaPa.QuadPart + DmaOffsetUcd;
    Ext->BounceVa = (PUCHAR)Ext->DmaVa + DmaOffsetBounce;
    Ext->BouncePa.QuadPart = Ext->DmaPa.QuadPart + DmaOffsetBounce;

    /* Record Exynos/Tensor VS_HCI registers safely at PASSIVE_LEVEL */
    UfsRegSetDword(L"Vs1100", UfsRead32(Ext, 0x1100U));
    UfsRegSetDword(L"Vs1104", UfsRead32(Ext, 0x1104U));
    UfsRegSetDword(L"Vs1108", UfsRead32(Ext, 0x1108U));
    UfsRegSetDword(L"Vs110C", UfsRead32(Ext, 0x110CU));
    UfsRegSetDword(L"Vs1110", UfsRead32(Ext, 0x1110U));
    UfsRegSetDword(L"Vs1114", UfsRead32(Ext, 0x1114U));
    UfsRegSetDword(L"Vs1160", UfsRead32(Ext, 0x1160U));
    UfsRegSetDword(L"Vs116C", UfsRead32(Ext, 0x116CU));
    UfsRegSetDword(L"Vs1120", UfsRead32(Ext, 0x1120U));
    UfsRegSetDword(L"Vs1124", UfsRead32(Ext, 0x1124U));
    UfsRegSetDword(L"Vs1128", UfsRead32(Ext, 0x1128U));
    UfsRegSetDword(L"Vs112C", UfsRead32(Ext, 0x112CU));
    UfsRegSetDword(L"Vs1130", UfsRead32(Ext, 0x1130U));
    UfsRegSetDword(L"Vs1134", UfsRead32(Ext, 0x1134U));
    UfsRegSetDword(L"Vs1138", UfsRead32(Ext, 0x1138U));
    UfsRegSetDword(L"Vs1148", UfsRead32(Ext, 0x1148U));

    /* One-shot PASSIVE_LEVEL INQUIRY probe on LUN 0 to verify real hardware DMA. */
    {
        ULONG W = 0;
        ULONG ProbeIs = 0;
        ULONG TurIs = 0;
        ULONG Nexus = UfsRead32(Ext, EXYNOS_UFS_VS_NEXUS_TYPE);
        UFSHCI_UTRD *Utrd = Ext->Utrl;
        UFS_UCD *Ucd = Ext->Ucd;
        PUCHAR B = (PUCHAR)Ext->BounceVa;

        UfsRegSetDword(L"IeBefore", UfsRead32(Ext, UFSHCI_REG_IE));
        UfsWrite32(Ext, UFSHCI_REG_IE, 0x71EF5U);
        UfsWrite32(Ext, UFSHCI_REG_IS, UfsRead32(Ext, UFSHCI_REG_IS));
        UfsRegSetDword(L"IeAfter", UfsRead32(Ext, UFSHCI_REG_IE));

        /* gs101/zuma per-link clock ungating + vendor CPORT regs (UfsDxe reference). */
        UfsRegSetDword(L"ClkStopBefore", UfsRead32(Ext, 0x11B0U));
        UfsRegSetDword(L"HciMiscBefore", UfsRead32(Ext, 0x11B4U));
        UfsRegSetDword(L"Vs1210Before", UfsRead32(Ext, 0x1210U));
        UfsRegSetDword(L"Vs1214Before", UfsRead32(Ext, 0x1214U));
        UfsWrite32(Ext, 0x11B0U, UfsRead32(Ext, 0x11B0U) & ~0x1FU);
        UfsWrite32(Ext, 0x11B4U, UfsRead32(Ext, 0x11B4U) & ~0xF0U);
        UfsWrite32(Ext, 0x1210U, 1U);
        UfsWrite32(Ext, 0x1214U, 0x22U);
        UfsDmaBarrier();
        StorPortStallExecution(100);
        UfsRegSetDword(L"ClkStopAfter", UfsRead32(Ext, 0x11B0U));
        UfsRegSetDword(L"HciMiscAfter", UfsRead32(Ext, 0x11B4U));
        UfsRegSetDword(L"Vs1210After", UfsRead32(Ext, 0x1210U));
        UfsRegSetDword(L"Vs1214After", UfsRead32(Ext, 0x1214U));

        UfsRegSetDword(L"RsrBefore", UfsRead32(Ext, UFSHCI_REG_UTRLRSR));
        UfsWrite32(Ext, UFSHCI_REG_UTRLRSR, 0U);
        while ((UfsRead32(Ext, UFSHCI_REG_UTRLRSR) & 1U) != 0U && W < 10000U) {
            StorPortStallExecution(1);
            W++;
        }
        UfsRegSetDword(L"RsrAfterStop", UfsRead32(Ext, UFSHCI_REG_UTRLRSR));
        UfsRegSetDword(L"RsrStopLoops", W);
        UfsWrite32(Ext, UFSHCI_REG_UTMRLRSR, 0U);
        UfsWrite32(Ext, UFSHCI_REG_UTRLBA, (ULONG)(Ext->UtrlPa.QuadPart & 0xFFFFFFFFULL));
        UfsWrite32(Ext, UFSHCI_REG_UTRLBAU, (ULONG)(Ext->UtrlPa.QuadPart >> 32));
        /* Valid zeroed UTMR list at same DMA block + 0x400 (1024B free after UTRL[32]). */
        UfsWrite32(Ext, UFSHCI_REG_UTMRLBA, (ULONG)((Ext->UtrlPa.QuadPart + 0x400ULL) & 0xFFFFFFFFULL));
        UfsWrite32(Ext, UFSHCI_REG_UTMRLBAU, (ULONG)((Ext->UtrlPa.QuadPart + 0x400ULL) >> 32));
        /* gs101 HCI_V2P1_CTRL: IA_TICK_SEL (bit16) */
        UfsRegSetDword(L"Vs118CBefore", UfsRead32(Ext, 0x118CU));
        UfsWrite32(Ext, 0x118CU, UfsRead32(Ext, 0x118CU) | (1U << 16));
        UfsDmaBarrier();
        UfsWrite32(Ext, UFSHCI_REG_UTRLRSR, 1U);
        UfsWrite32(Ext, UFSHCI_REG_UTMRLRSR, 1U);
        UfsDmaBarrier();
        UfsRegSetDword(L"Vs118CAfter", UfsRead32(Ext, 0x118CU));
        UfsRegSetDword(L"UtmrBa", UfsRead32(Ext, UFSHCI_REG_UTMRLBA));
        UfsRegSetDword(L"UtmrRsr", UfsRead32(Ext, UFSHCI_REG_UTMRLRSR));
        UfsRegSetDword(L"RsrAfterStart", UfsRead32(Ext, UFSHCI_REG_UTRLRSR));
        UfsRegSetDword(L"HceAfterStart", UfsRead32(Ext, UFSHCI_REG_HCE));
        UfsRegSetDword(L"HcsAfterStart", UfsRead32(Ext, UFSHCI_REG_HCS));
        UfsRegSetDword(L"BaAfterStart", UfsRead32(Ext, UFSHCI_REG_UTRLBA));

        UfsRegSetDword(L"RbUtrlBa", UfsRead32(Ext, UFSHCI_REG_UTRLBA));
        UfsRegSetDword(L"RbUtrlRsr", UfsRead32(Ext, UFSHCI_REG_UTRLRSR));
        UfsRegSetDword(L"RbUtrlDbr", UfsRead32(Ext, UFSHCI_REG_UTRLDBR));
        UfsRegSetDword(L"Vs1144", UfsRead32(Ext, 0x1144U));
        UfsRegSetDword(L"Vs1150", UfsRead32(Ext, 0x1150U));
        UfsRegSetDword(L"Vs1154", UfsRead32(Ext, 0x1154U));
        UfsRegSetDword(L"Vs1158", UfsRead32(Ext, 0x1158U));
        UfsRegSetDword(L"Vs115C", UfsRead32(Ext, 0x115CU));

        /* Read-only DME_GET(PA_PWRMODE=0x1571) to check if UniPro link is in FAST/SLOW/H8 */
        if ((UfsRead32(Ext, UFSHCI_REG_HCS) & (1U << 3)) != 0U) {
            ULONG Uw = 0;
            UfsWrite32(Ext, UFSHCI_REG_IS, (1U << 10));
            UfsWrite32(Ext, 0x94U, 0x15710000U); /* UICCMDARG1 = PA_PWRMODE */
            UfsWrite32(Ext, 0x98U, 0U);          /* UICCMDARG2 */
            UfsWrite32(Ext, 0x9CU, 0U);          /* UICCMDARG3 */
            UfsDmaBarrier();
            UfsWrite32(Ext, 0x90U, 0x01U);       /* DME_GET */
            while (((UfsRead32(Ext, UFSHCI_REG_IS) & (1U << 10)) == 0U) && Uw < 50000U) {
                StorPortStallExecution(1);
                Uw++;
            }
            UfsRegSetDword(L"DmeIs", UfsRead32(Ext, UFSHCI_REG_IS));
            UfsRegSetDword(L"DmeRes", UfsRead32(Ext, 0x98U));
            UfsRegSetDword(L"DmePwrMode", UfsRead32(Ext, 0x9CU));
            UfsWrite32(Ext, UFSHCI_REG_IS, (1U << 10));

            /* Query CPORT/device-id attributes before any configuration. */
            {
                ULONG A2 = 0, A3 = 0;
                UfsUicCommand(Ext, 0x01U, (0x4020U << 16), 0U, 0U, &A2, &A3);
                UfsRegSetDword(L"CportBefore", A3);
                UfsRegSetDword(L"CportBeforeRes", A2);
            }
            /* gs101/zuma post-link transport config: IA off, AXI burst, ACG + CPORT connect. */
            UfsRegSetDword(L"IacrBefore", UfsRead32(Ext, 0x4CU));
            UfsWrite32(Ext, 0x4CU, 0U);
            UfsRegSetDword(L"Vs116CBefore", UfsRead32(Ext, 0x116CU));
            UfsWrite32(Ext, 0x116CU, 0x98000003U);
            UfsRegSetDword(L"Vs1200Before", UfsRead32(Ext, 0x1200U));
            UfsWrite32(Ext, 0x1200U, UfsRead32(Ext, 0x1200U) & ~1U);
            UfsDmaBarrier();
            {
                static const ULONG Attrs[8] = {
                    0x4020U, 0x3000U, 0x3001U, 0x4021U, 0x4022U, 0x4025U, 0x4023U, 0x4020U
                };
                static const ULONG Vals[8] = { 0U, 0U, 1U, 1U, 0U, 6U, 0U, 1U };
                ULONG CportSetOk = 0, CportSetRes = 0, i;
                for (i = 0; i < 8U; i++) {
                    ULONG A2 = 0;
                    if (UfsUicCommand(Ext, 0x02U, (Attrs[i] << 16), 0U, Vals[i], &A2, NULL)) {
                        if ((A2 & 0xFFU) == 0U) { CportSetOk++; }
                        if ((A2 & 0xFFU) != 0U && CportSetRes == 0U) { CportSetRes = A2; }
                    }
                }
                UfsRegSetDword(L"CportSetOk", CportSetOk);
                UfsRegSetDword(L"CportSetRes", CportSetRes);
                {
                    ULONG A2 = 0, A3 = 0;
                    UfsUicCommand(Ext, 0x01U, (0x4020U << 16), 0U, 0U, &A2, &A3);
                    UfsRegSetDword(L"CportAfter", A3);
                    UfsRegSetDword(L"CportAfterRes", A2);
                }
            }
            UfsRegSetDword(L"IacrAfter", UfsRead32(Ext, 0x4CU));
            UfsRegSetDword(L"Vs116CAfter", UfsRead32(Ext, 0x116CU));
        }

        UfsRegSetDword(L"RsrBeforeNop", UfsRead32(Ext, UFSHCI_REG_UTRLRSR));
        UfsRegSetDword(L"HceBeforeNop", UfsRead32(Ext, UFSHCI_REG_HCE));
        UfsRegSetDword(L"HcsBeforeNop", UfsRead32(Ext, UFSHCI_REG_HCS));
        UfsRegSetDword(L"BaBeforeNop", UfsRead32(Ext, UFSHCI_REG_UTRLBA));
        /* C0) NOP OUT UPIU with command_type=1 (Linux) and command_type=0 (UfsDxe). */
        {
            ULONG Variant;
            for (Variant = 0; Variant < 2U; Variant++) {
                ULONG NopIs = 0;
                UfsZeroUncached(Ucd, sizeof(*Ucd));
                UfsZeroUncached(Utrd, sizeof(*Utrd));
                Ucd->Cmd.TransactionType = 0x00U; /* UPIU_TRANSACTION_NOP_OUT */
                Ucd->Cmd.TaskTag = (UCHAR)(4U + Variant);
                Utrd->Dw0 = (Variant == 0U) ? 0x11000000U : 0x01000000U;
                Utrd->Dw2 = UFS_OCS_INVALID_VALUE;
                Utrd->Ucba = (ULONG)(Ext->UcdPa.QuadPart & 0xFFFFFFFFULL);
                Utrd->Ucbau = (ULONG)(Ext->UcdPa.QuadPart >> 32);
                Utrd->RespLength = (USHORT)sizeof(UFS_RESP_UPIU);
                Utrd->RespOffset = (USHORT)FIELD_OFFSET(UFS_UCD, Resp);
                Utrd->PrdtLength = 0;
                Utrd->PrdtOffset = 0;
                UfsDmaBarrier();
                UfsWrite32(Ext, EXYNOS_UFS_VS_NEXUS_TYPE, Nexus | 1U);
                UfsDmaBarrier();
                UfsWrite32(Ext, UFSHCI_REG_IS, UfsRead32(Ext, UFSHCI_REG_IS));
                UfsWrite32(Ext, UFSHCI_REG_UTRLDBR, 1U);
                UfsWaitSlotComplete(Ext, &NopIs);
                UfsDmaBarrier();
                if (Variant == 0U) {
                    UfsRegSetDword(L"Nop1Dbr", UfsRead32(Ext, UFSHCI_REG_UTRLDBR));
                    UfsRegSetDword(L"Nop1Is", NopIs);
                    UfsRegSetDword(L"Nop1Ocs", Utrd->Dw2);
                    UfsRegSetDword(L"Nop1Resp", (ULONG)Ucd->Resp.TransactionType | ((ULONG)Ucd->Resp.Response << 8));
                } else {
                    UfsRegSetDword(L"Nop0Dbr", UfsRead32(Ext, UFSHCI_REG_UTRLDBR));
                    UfsRegSetDword(L"Nop0Is", NopIs);
                    UfsRegSetDword(L"Nop0Ocs", Utrd->Dw2);
                    UfsRegSetDword(L"Nop0Resp", (ULONG)Ucd->Resp.TransactionType | ((ULONG)Ucd->Resp.Response << 8));
                }
                if ((UfsRead32(Ext, UFSHCI_REG_UTRLDBR) & 1U) != 0U) {
                    UfsWrite32(Ext, UFSHCI_REG_UTRLCLR, 1U);
                    StorPortStallExecution(100);
                }
            }
        }

        /* A0) Zero-data TUR with ABL's exact NEXUS bit 0 = 0 (0xFFFFFFFE) */
        UfsZeroUncached(Ucd, sizeof(*Ucd));
        UfsZeroUncached(Utrd, sizeof(*Utrd));
        Ucd->Cmd.TransactionType = UPIU_TX_COMMAND;
        Ucd->Cmd.Flags = UPIU_CMD_FLAGS_NONE;
        Ucd->Cmd.Lun = 0;
        Ucd->Cmd.TaskTag = 0;
        Utrd->Dw0 = UFS_UTRD_CT_UFS_STORAGE | UFS_UTRD_DD_NONE;
        Utrd->Dw2 = UFS_OCS_INVALID_VALUE;
        Utrd->Ucba = (ULONG)(Ext->UcdPa.QuadPart & 0xFFFFFFFFULL);
        Utrd->Ucbau = (ULONG)(Ext->UcdPa.QuadPart >> 32);
        Utrd->RespLength = (USHORT)sizeof(UFS_RESP_UPIU);
        Utrd->RespOffset = (USHORT)FIELD_OFFSET(UFS_UCD, Resp);
        Utrd->PrdtLength = 0;
        Utrd->PrdtOffset = 0;
        UfsDmaBarrier();
        UfsWrite32(Ext, EXYNOS_UFS_VS_NEXUS_TYPE, Nexus & ~1U);
        UfsDmaBarrier();
        UfsWrite32(Ext, UFSHCI_REG_IS, UfsRead32(Ext, UFSHCI_REG_IS));
        UfsWrite32(Ext, UFSHCI_REG_UTRLDBR, 1U);
        {
            ULONG Elapsed = 0;
            while (Elapsed < 50000U) {
                if ((UfsRead32(Ext, UFSHCI_REG_UTRLDBR) & 1U) == 0U) break;
                StorPortStallExecution(10);
                Elapsed += 10;
            }
        }
        UfsDmaBarrier();
        UfsRegSetDword(L"Tur0Is", UfsRead32(Ext, UFSHCI_REG_IS));
        UfsRegSetDword(L"Tur0Dbr", UfsRead32(Ext, UFSHCI_REG_UTRLDBR));
        UfsRegSetDword(L"Tur0Ocs", Utrd->Dw2);
        UfsRegSetDword(L"Tur0Resp",
                       (ULONG)Ucd->Resp.Response | ((ULONG)Ucd->Resp.Status << 8));
        if ((UfsRead32(Ext, UFSHCI_REG_UTRLDBR) & 1U) != 0U) {
            UfsWrite32(Ext, UFSHCI_REG_UTRLCLR, 1U);
            StorPortStallExecution(100);
        }

        /* A) Zero-data TEST UNIT READY (0x00, PrdtLength = 0) with NEXUS bit 0 = 1 */
        UfsZeroUncached(Ucd, sizeof(*Ucd));
        UfsZeroUncached(Utrd, sizeof(*Utrd));
        Ucd->Cmd.TransactionType = UPIU_TX_COMMAND;
        Ucd->Cmd.Flags = UPIU_CMD_FLAGS_NONE;
        Ucd->Cmd.Lun = 0;
        Ucd->Cmd.TaskTag = 1;
        Utrd->Dw0 = UFS_UTRD_CT_UFS_STORAGE | UFS_UTRD_DD_NONE;
        Utrd->Dw2 = UFS_OCS_INVALID_VALUE;
        Utrd->Ucba = (ULONG)(Ext->UcdPa.QuadPart & 0xFFFFFFFFULL);
        Utrd->Ucbau = (ULONG)(Ext->UcdPa.QuadPart >> 32);
        Utrd->RespLength = (USHORT)sizeof(UFS_RESP_UPIU);
        Utrd->RespOffset = (USHORT)FIELD_OFFSET(UFS_UCD, Resp);
        Utrd->PrdtLength = 0;
        Utrd->PrdtOffset = 0;
        UfsDmaBarrier();
        UfsWrite32(Ext, EXYNOS_UFS_VS_NEXUS_TYPE, Nexus | 1U);
        UfsDmaBarrier();
        UfsWrite32(Ext, UFSHCI_REG_IS, UfsRead32(Ext, UFSHCI_REG_IS));
        UfsWrite32(Ext, UFSHCI_REG_UTRLDBR, 1U);
        UfsWaitSlotComplete(Ext, &TurIs);
        UfsDmaBarrier();
        UfsRegSetDword(L"TurIs", TurIs);
        UfsRegSetDword(L"TurDbr", UfsRead32(Ext, UFSHCI_REG_UTRLDBR));
        UfsRegSetDword(L"TurOcs", Utrd->Dw2);
        if ((UfsRead32(Ext, UFSHCI_REG_UTRLDBR) & 1U) != 0U) {
            UfsWrite32(Ext, UFSHCI_REG_UTRLCLR, 1U);
            StorPortStallExecution(100);
        }

        /* B) 36-byte INQUIRY (0x12, PrdtLength = 1) */
        UfsZeroUncached(Ucd, sizeof(*Ucd));
        UfsZeroUncached(Utrd, sizeof(*Utrd));
        UfsZeroUncached(B, 64);
        Ucd->Cmd.TransactionType = UPIU_TX_COMMAND;
        Ucd->Cmd.Flags = UPIU_CMD_FLAGS_READ;
        Ucd->Cmd.Lun = 0;
        Ucd->Cmd.TaskTag = 2;
        WriteBe32(Ucd->Cmd.ExpectedDataLen, 36);
        Ucd->Cmd.Cdb[0] = 0x12; /* INQUIRY */
        Ucd->Cmd.Cdb[4] = 36;
        Ucd->Prdt[0].BaseAddr = (ULONG)(Ext->BouncePa.QuadPart & 0xFFFFFFFFULL);
        Ucd->Prdt[0].BaseAddrUpper = (ULONG)(Ext->BouncePa.QuadPart >> 32);
        Ucd->Prdt[0].ByteCount = 35;

        Utrd->Dw0 = UFS_UTRD_CT_UFS_STORAGE | UFS_UTRD_DD_FROM_DEVICE;
        Utrd->Dw2 = UFS_OCS_INVALID_VALUE;
        Utrd->Ucba = (ULONG)(Ext->UcdPa.QuadPart & 0xFFFFFFFFULL);
        Utrd->Ucbau = (ULONG)(Ext->UcdPa.QuadPart >> 32);
        Utrd->RespLength = (USHORT)sizeof(UFS_RESP_UPIU);
        Utrd->RespOffset = (USHORT)FIELD_OFFSET(UFS_UCD, Resp);
        Utrd->PrdtLength = (USHORT)sizeof(UFSHCI_PRDT_ENTRY);
        Utrd->PrdtOffset = (USHORT)FIELD_OFFSET(UFS_UCD, Prdt);
        UfsDmaBarrier();

        UfsWrite32(Ext, EXYNOS_UFS_VS_NEXUS_TYPE, Nexus | 1U);
        UfsDmaBarrier();
        UfsRegSetDword(L"ProbeNexus", UfsRead32(Ext, EXYNOS_UFS_VS_NEXUS_TYPE));
        UfsWrite32(Ext, UFSHCI_REG_IS, UfsRead32(Ext, UFSHCI_REG_IS));
        UfsWrite32(Ext, UFSHCI_REG_UTRLDBR, 1U);

        UfsWaitSlotComplete(Ext, &ProbeIs);
        UfsDmaBarrier();
        UfsRegSetDword(L"ProbeHcs", UfsRead32(Ext, UFSHCI_REG_HCS));
        UfsRegSetDword(L"ProbeIs", ProbeIs);
        UfsRegSetDword(L"ProbeDbr", UfsRead32(Ext, UFSHCI_REG_UTRLDBR));
        UfsRegSetDword(L"ProbeOcs", Utrd->Dw2);
        UfsRegSetDword(L"ProbeResp",
                       (ULONG)Ucd->Resp.Response |
                       ((ULONG)Ucd->Resp.Status << 8) |
                       ((ULONG)Ucd->Resp.SenseData[2] << 16));
        UfsRegSetDword(L"ProbeVend0",
                       (ULONG)B[8] | ((ULONG)B[9] << 8) | ((ULONG)B[10] << 16) | ((ULONG)B[11] << 24));
        UfsRegSetDword(L"ProbeVend1",
                       (ULONG)B[12] | ((ULONG)B[13] << 8) | ((ULONG)B[14] << 16) | ((ULONG)B[15] << 24));
        UfsRegSetDword(L"UtrlDw0", Utrd->Dw0);
        UfsRegSetDword(L"UtrlDw2", Utrd->Dw2);
        UfsRegSetDword(L"UtrlUcba", Utrd->Ucba);
        UfsRegSetDword(L"UtrlUcbau", Utrd->Ucbau);
        UfsRegSetDword(L"UtrlDw6", ((ULONG)Utrd->RespLength) | ((ULONG)Utrd->RespOffset << 16));
        UfsRegSetDword(L"UtrlDw7", ((ULONG)Utrd->PrdtLength) | ((ULONG)Utrd->PrdtOffset << 16));
        UfsRegSetDword(L"UcdCmdW0", *(PULONG)&Ucd->Cmd);

        /* D) Slot 1 (UTRL[1], doorbell bit 1) TUR: Linux reserves slot 0 for devman. */
        {
            UFSHCI_UTRD *Utrd1 = (UFSHCI_UTRD *)((PUCHAR)Ext->Utrl + sizeof(UFSHCI_UTRD));
            ULONG S1Is = 0, S1Wait = 0;
            UfsZeroUncached(Ucd, sizeof(*Ucd));
            UfsZeroUncached(Utrd1, sizeof(*Utrd1));
            Ucd->Cmd.TransactionType = UPIU_TX_COMMAND;
            Ucd->Cmd.Flags = UPIU_CMD_FLAGS_NONE;
            Ucd->Cmd.Lun = 0;
            Ucd->Cmd.TaskTag = 1;
            Utrd1->Dw0 = UFS_UTRD_CT_UFS_STORAGE | UFS_UTRD_DD_NONE;
            Utrd1->Dw2 = UFS_OCS_INVALID_VALUE;
            Utrd1->Ucba = (ULONG)(Ext->UcdPa.QuadPart & 0xFFFFFFFFULL);
            Utrd1->Ucbau = (ULONG)(Ext->UcdPa.QuadPart >> 32);
            Utrd1->RespLength = (USHORT)sizeof(UFS_RESP_UPIU);
            Utrd1->RespOffset = (USHORT)FIELD_OFFSET(UFS_UCD, Resp);
            Utrd1->PrdtLength = 0;
            Utrd1->PrdtOffset = 0;
            UfsDmaBarrier();
            UfsWrite32(Ext, EXYNOS_UFS_VS_NEXUS_TYPE, Nexus | 1U);
            UfsDmaBarrier();
            UfsWrite32(Ext, UFSHCI_REG_IS, UfsRead32(Ext, UFSHCI_REG_IS));
            UfsWrite32(Ext, UFSHCI_REG_UTRLDBR, 2U);
            while (S1Wait < 50000U) {
                if ((UfsRead32(Ext, UFSHCI_REG_UTRLDBR) & 2U) == 0U) { break; }
                StorPortStallExecution(10);
                S1Wait += 10;
            }
            S1Is = UfsRead32(Ext, UFSHCI_REG_IS);
            UfsDmaBarrier();
            UfsRegSetDword(L"Slot1Dbr", UfsRead32(Ext, UFSHCI_REG_UTRLDBR));
            UfsRegSetDword(L"Slot1Is", S1Is);
            UfsRegSetDword(L"Slot1Ocs", Utrd1->Dw2);
            UfsRegSetDword(L"Slot1Resp", (ULONG)Ucd->Resp.TransactionType | ((ULONG)Ucd->Resp.Response << 8) | ((ULONG)Ucd->Resp.Status << 16));
            if ((UfsRead32(Ext, UFSHCI_REG_UTRLDBR) & 2U) != 0U) {
                UfsWrite32(Ext, UFSHCI_REG_UTRLCLR, 2U);
                StorPortStallExecution(100);
            }
        }

        /* E) Proper HCE disable/poll, program lists while disabled, enable + 1ms wait, then TUR. */
        {
            ULONG H0Wait = 0, H1Wait = 0, E0Val = 0, E1Val = 0, EIs = 0;
            UfsWrite32(Ext, UFSHCI_REG_IE, 0x71EF5U);
            UfsWrite32(Ext, UFSHCI_REG_HCE, 0U);
            while ((UfsRead32(Ext, UFSHCI_REG_HCE) & 1U) != 0U && H0Wait < 10000U) {
                StorPortStallExecution(10);
                H0Wait += 10;
            }
            E0Val = UfsRead32(Ext, UFSHCI_REG_HCE);
            UfsWrite32(Ext, UFSHCI_REG_UTRLRSR, 0U);
            UfsWrite32(Ext, UFSHCI_REG_UTMRLRSR, 0U);
            UfsWrite32(Ext, UFSHCI_REG_UTRLBA, (ULONG)(Ext->UtrlPa.QuadPart & 0xFFFFFFFFULL));
            UfsWrite32(Ext, UFSHCI_REG_UTRLBAU, (ULONG)(Ext->UtrlPa.QuadPart >> 32));
            UfsWrite32(Ext, UFSHCI_REG_UTMRLBA, (ULONG)((Ext->UtrlPa.QuadPart + 0x400ULL) & 0xFFFFFFFFULL));
            UfsWrite32(Ext, UFSHCI_REG_UTMRLBAU, (ULONG)((Ext->UtrlPa.QuadPart + 0x400ULL) >> 32));
            UfsWrite32(Ext, UFSHCI_REG_UTRLRSR, 1U);
            UfsWrite32(Ext, UFSHCI_REG_UTMRLRSR, 1U);
            UfsDmaBarrier();
            UfsWrite32(Ext, UFSHCI_REG_HCE, 1U);
            StorPortStallExecution(1000);
            while ((UfsRead32(Ext, UFSHCI_REG_HCE) & 1U) == 0U && H1Wait < 50000U) {
                StorPortStallExecution(10);
                H1Wait += 10;
            }
            E1Val = UfsRead32(Ext, UFSHCI_REG_HCE);
            UfsRegSetDword(L"Hce0Wait", H0Wait);
            UfsRegSetDword(L"Hce0Val", E0Val);
            UfsRegSetDword(L"Hce1Wait", H1Wait);
            UfsRegSetDword(L"Hce1Val", E1Val);
            UfsRegSetDword(L"HcsAfterReset", UfsRead32(Ext, UFSHCI_REG_HCS));
            UfsRegSetDword(L"RsrAfterReset", UfsRead32(Ext, UFSHCI_REG_UTRLRSR));
            UfsRegSetDword(L"BaAfterReset", UfsRead32(Ext, UFSHCI_REG_UTRLBA));

            UfsZeroUncached(Ucd, sizeof(*Ucd));
            UfsZeroUncached(Utrd, sizeof(*Utrd));
            Ucd->Cmd.TransactionType = UPIU_TX_COMMAND;
            Ucd->Cmd.Flags = UPIU_CMD_FLAGS_NONE;
            Ucd->Cmd.Lun = 0;
            Ucd->Cmd.TaskTag = 5;
            Utrd->Dw0 = UFS_UTRD_CT_UFS_STORAGE | UFS_UTRD_DD_NONE;
            Utrd->Dw2 = UFS_OCS_INVALID_VALUE;
            Utrd->Ucba = (ULONG)(Ext->UcdPa.QuadPart & 0xFFFFFFFFULL);
            Utrd->Ucbau = (ULONG)(Ext->UcdPa.QuadPart >> 32);
            Utrd->RespLength = (USHORT)sizeof(UFS_RESP_UPIU);
            Utrd->RespOffset = (USHORT)FIELD_OFFSET(UFS_UCD, Resp);
            Utrd->PrdtLength = 0;
            Utrd->PrdtOffset = 0;
            UfsDmaBarrier();
            UfsWrite32(Ext, EXYNOS_UFS_VS_NEXUS_TYPE, 0xFFFFFFFFU);
            UfsDmaBarrier();
            UfsWrite32(Ext, UFSHCI_REG_IS, UfsRead32(Ext, UFSHCI_REG_IS));
            UfsWrite32(Ext, UFSHCI_REG_UTRLDBR, 1U);
            UfsWaitSlotComplete(Ext, &EIs);
            UfsDmaBarrier();
            UfsRegSetDword(L"HceRstIs", EIs);
            UfsRegSetDword(L"HceRstDbr", UfsRead32(Ext, UFSHCI_REG_UTRLDBR));
            UfsRegSetDword(L"HceRstOcs", Utrd->Dw2);
            UfsRegSetDword(L"HceRstResp", (ULONG)Ucd->Resp.TransactionType | ((ULONG)Ucd->Resp.Response << 8) | ((ULONG)Ucd->Resp.Status << 16));
        }

        /* C) Host controller soft reset (HCE 1->0->1), then clean UTRL restart + TUR */
        {
            ULONG SaveHce = UfsRead32(Ext, UFSHCI_REG_HCE);
            ULONG Wait = 0;
            ULONG RstIs = 0;

            UfsWrite32(Ext, UFSHCI_REG_HCE, SaveHce & ~UFSHCI_HCE_ENABLE);
            StorPortStallExecution(100);
            UfsWrite32(Ext, UFSHCI_REG_HCE, SaveHce | UFSHCI_HCE_ENABLE);
            while (Wait < 100000U) {
                ULONG HcsNow = UfsRead32(Ext, UFSHCI_REG_HCS);
                if ((HcsNow & UFSHCI_HCS_UTRLRDY) != 0U && (HcsNow & UFSHCI_HCS_DP) != 0U) {
                    break;
                }
                StorPortStallExecution(10);
                Wait += 10;
            }
            UfsRegSetDword(L"RstHce", UfsRead32(Ext, UFSHCI_REG_HCE));
            UfsRegSetDword(L"RstHcs", UfsRead32(Ext, UFSHCI_REG_HCS));
            UfsRegSetDword(L"RstWait", Wait);

            UfsWrite32(Ext, UFSHCI_REG_IE, 0x71EF5U);
            UfsWrite32(Ext, UFSHCI_REG_IS, UfsRead32(Ext, UFSHCI_REG_IS));
            UfsWrite32(Ext, UFSHCI_REG_UTRLRSR, 0U);
            Wait = 0;
            while ((UfsRead32(Ext, UFSHCI_REG_UTRLRSR) & 1U) != 0U && Wait < 10000U) {
                StorPortStallExecution(1);
                Wait++;
            }
            UfsWrite32(Ext, UFSHCI_REG_UTRLBA, (ULONG)(Ext->UtrlPa.QuadPart & 0xFFFFFFFFULL));
            UfsWrite32(Ext, UFSHCI_REG_UTRLBAU, (ULONG)(Ext->UtrlPa.QuadPart >> 32));
            UfsDmaBarrier();
            UfsWrite32(Ext, UFSHCI_REG_UTRLRSR, 1U);
            UfsWrite32(Ext, UFSHCI_REG_UTMRLRSR, 1U);
            UfsDmaBarrier();

            UfsZeroUncached(Ucd, sizeof(*Ucd));
            UfsZeroUncached(Utrd, sizeof(*Utrd));
            Ucd->Cmd.TransactionType = UPIU_TX_COMMAND;
            Ucd->Cmd.Flags = UPIU_CMD_FLAGS_NONE;
            Ucd->Cmd.Lun = 0;
            Ucd->Cmd.TaskTag = 3;
            Utrd->Dw0 = UFS_UTRD_CT_UFS_STORAGE | UFS_UTRD_DD_NONE;
            Utrd->Dw2 = UFS_OCS_INVALID_VALUE;
            Utrd->Ucba = (ULONG)(Ext->UcdPa.QuadPart & 0xFFFFFFFFULL);
            Utrd->Ucbau = (ULONG)(Ext->UcdPa.QuadPart >> 32);
            Utrd->RespLength = (USHORT)sizeof(UFS_RESP_UPIU);
            Utrd->RespOffset = (USHORT)FIELD_OFFSET(UFS_UCD, Resp);
            Utrd->PrdtLength = 0;
            Utrd->PrdtOffset = 0;
            UfsDmaBarrier();
            UfsWrite32(Ext, EXYNOS_UFS_VS_NEXUS_TYPE, UfsRead32(Ext, EXYNOS_UFS_VS_NEXUS_TYPE) | 1U);
            UfsDmaBarrier();
            UfsWrite32(Ext, UFSHCI_REG_IS, UfsRead32(Ext, UFSHCI_REG_IS));
            UfsWrite32(Ext, UFSHCI_REG_UTRLDBR, 1U);
            UfsWaitSlotComplete(Ext, &RstIs);
            UfsDmaBarrier();
            UfsRegSetDword(L"RstIs", RstIs);
            UfsRegSetDword(L"RstDbr", UfsRead32(Ext, UFSHCI_REG_UTRLDBR));
            UfsRegSetDword(L"RstOcs", Utrd->Dw2);
            UfsRegSetDword(L"RstResp",
                           (ULONG)Ucd->Resp.Response | ((ULONG)Ucd->Resp.Status << 8));
        }
    }

        /* F) Full Exynos host SW reset + DME_LINKSTARTUP + CPORT + operational + slot-31 TUR. */
        {
            ULONG FullWait = 0, FullIs = 0, FullA2 = 0, FullA3 = 0, FVar;
            ULONG MiscSaved = UfsRead32(Ext, 0x11B4U);
            UFS_UCD *FUcd = Ext->Ucd;
            UfsWrite32(Ext, UFSHCI_REG_IE, 0U);
            UfsWrite32(Ext, UFSHCI_REG_HCE, 0U);
            while ((UfsRead32(Ext, UFSHCI_REG_HCE) & 1U) != 0U && FullWait < 10000U) {
                StorPortStallExecution(10);
                FullWait += 10;
            }
            UfsRegSetDword(L"FullHce0", UfsRead32(Ext, UFSHCI_REG_HCE));
            UfsWrite32(Ext, 0x11B4U, MiscSaved & ~0x10U);
            UfsWrite32(Ext, 0x1150U, 3U);
            FullWait = 0;
            while ((UfsRead32(Ext, 0x1150U) & 3U) != 0U && FullWait < 10000U) {
                StorPortStallExecution(10);
                FullWait += 10;
            }
            UfsRegSetDword(L"FullSwRstWait", FullWait);
            UfsRegSetDword(L"FullSwRstVal", UfsRead32(Ext, 0x1150U));
            UfsWrite32(Ext, 0x11B4U, MiscSaved);
            UfsWrite32(Ext, UFSHCI_REG_HCE, 1U);
            StorPortStallExecution(1000);
            FullWait = 0;
            while ((UfsRead32(Ext, UFSHCI_REG_HCE) & 1U) == 0U && FullWait < 50000U) {
                StorPortStallExecution(10);
                FullWait += 10;
            }
            UfsRegSetDword(L"FullHce1", UfsRead32(Ext, UFSHCI_REG_HCE));
            UfsRegSetDword(L"FullHce1Wait", FullWait);

            UfsWrite32(Ext, 0x11B4U, UfsRead32(Ext, 0x11B4U) | 0x10U);
            UfsWrite32(Ext, 0x11B0U, UfsRead32(Ext, 0x11B0U) & ~0x1FU);
            UfsWrite32(Ext, 0x11B4U, UfsRead32(Ext, 0x11B4U) & ~0xF0U);
            UfsWrite32(Ext, 0x117CU, 0x80002020U);
            UfsWrite32(Ext, 0x1180U, 0x80000007U);
            UfsWrite32(Ext, 0x1184U, 0x80000017U);

            UfsWrite32(Ext, UFSHCI_REG_IE, 0x71EF5U);
            UfsRegSetDword(L"FullPreIe", UfsRead32(Ext, UFSHCI_REG_IE));

            {
                static const ULONG PreAttrs[3] = { 0x1564U, 0x956AU, 0x956DU };
                static const ULONG PreVals[3]  = { 0xFFU, 0x90913C1CU, 0xE01C115FU };
                for (FVar = 0; FVar < 3U; FVar++) {
                    UfsUicCommand(Ext, 0x02U, PreAttrs[FVar] << 16, 0U, PreVals[FVar], &FullA2, NULL);
                }
            }
            UfsUicCommand(Ext, 0x02U, 0x0200U << 16, 0U, 0x40U, &FullA2, NULL);
            {
                static const ULONG RxAttrs[8] = { 0x12U, 0x11U, 0x1BU, 0x1CU, 0x1DU, 0x2FU, 0x84U, 0x25U };
                static const ULONG RxVals[8]  = { 6U, 0U, 0x02U, 0xB7U, 0x50U, 0x69U, 1U, 0xF6U };
                ULONG Lane;
                for (Lane = 0; Lane < 2U; Lane++) {
                    for (FVar = 0; FVar < 8U; FVar++) {
                        ULONG Sel = 4U + Lane;
                        UfsUicCommand(Ext, 0x02U, (RxAttrs[FVar] << 16) | Sel, 0U, RxVals[FVar], &FullA2, NULL);
                    }
                }
                for (Lane = 0; Lane < 2U; Lane++) {
                    UfsUicCommand(Ext, 0x02U, (0xAAU << 16) | Lane, 0U, 6U, &FullA2, NULL);
                    UfsUicCommand(Ext, 0x02U, (0xA9U << 16) | Lane, 0U, 0x02U, &FullA2, NULL);
                    UfsUicCommand(Ext, 0x02U, (0xABU << 16) | Lane, 0U, 0x08U, &FullA2, NULL);
                    UfsUicCommand(Ext, 0x02U, (0xACU << 16) | Lane, 0U, 0xB1U, &FullA2, NULL);
                    UfsUicCommand(Ext, 0x02U, (0xADU << 16) | Lane, 0U, 0x00U, &FullA2, NULL);
                    UfsUicCommand(Ext, 0x02U, (0x04U << 16) | Lane, 0U, 1U, &FullA2, NULL);
                    UfsUicCommand(Ext, 0x02U, (0x7FU << 16) | Lane, 0U, 0U, &FullA2, NULL);
                }
            }
            UfsUicCommand(Ext, 0x02U, 0x0200U << 16, 0U, 0U, &FullA2, NULL);
            UfsUicCommand(Ext, 0x02U, 0x155EU << 16, 0U, 0U, &FullA2, NULL);
            UfsUicCommand(Ext, 0x02U, 0x3000U << 16, 0U, 0U, &FullA2, NULL);
            UfsUicCommand(Ext, 0x02U, 0x3001U << 16, 0U, 1U, &FullA2, NULL);
            UfsUicCommand(Ext, 0x02U, 0x4021U << 16, 0U, 1U, &FullA2, NULL);
            UfsUicCommand(Ext, 0x02U, 0x4020U << 16, 0U, 1U, &FullA2, NULL);
            UfsUicCommand(Ext, 0x02U, 0xA006U << 16, 0U, 0x8000U, &FullA2, NULL);

            UfsRegSetDword(L"FullLinkOk", UfsUicCommand(Ext, 0x16U, 0U, 0U, 0U, &FullA2, &FullA3) ? 1U : 0U);
            UfsRegSetDword(L"FullLinkA2", FullA2);
            UfsRegSetDword(L"FullLinkA3", FullA3);
            UfsRegSetDword(L"FullHcs", UfsRead32(Ext, UFSHCI_REG_HCS));
            UfsRegSetDword(L"FullUecpa", UfsRead32(Ext, 0x38U));

            if ((UfsRead32(Ext, UFSHCI_REG_HCS) & UFSHCI_HCS_DP) != 0U) {
                UfsWrite32(Ext, 0x118CU, UfsRead32(Ext, 0x118CU) | (1U << 16));
                UfsWrite32(Ext, 0x110CU, 0xB2U);
                UfsWrite32(Ext, 0x1160U, 0x0AU);
                UfsWrite32(Ext, 0x1100U, 0x0CU);
                UfsWrite32(Ext, 0x1104U, 0x0CU);
                UfsWrite32(Ext, 0x1140U, 0xFFFFFFFFU);
                UfsWrite32(Ext, 0x1144U, 0xFFFFFFFFU);
                UfsWrite32(Ext, 0x116CU, 0x98000003U);
                {
                    static const ULONG CAttrs[8] = { 0x4020U, 0x3000U, 0x3001U, 0x4021U, 0x4022U, 0x4025U, 0x4023U, 0x4020U };
                    static const ULONG CVals[8] = { 0U, 0U, 1U, 1U, 0U, 6U, 0U, 1U };
                    for (FVar = 0; FVar < 8U; FVar++) {
                        UfsUicCommand(Ext, 0x02U, CAttrs[FVar] << 16, 0U, CVals[FVar], &FullA2, NULL);
                    }
                }
                UfsWrite32(Ext, UFSHCI_REG_IE, 0x71EF5U);
                UfsWrite32(Ext, 0x4CU, 0U);
                UfsWrite32(Ext, UFSHCI_REG_UTMRLRSR, 0U);
                UfsWrite32(Ext, UFSHCI_REG_UTRLBA, (ULONG)(Ext->UtrlPa.QuadPart & 0xFFFFFFFFULL));
                UfsWrite32(Ext, UFSHCI_REG_UTRLBAU, (ULONG)(Ext->UtrlPa.QuadPart >> 32));
                UfsWrite32(Ext, UFSHCI_REG_UTMRLBA, (ULONG)((Ext->UtrlPa.QuadPart + 0x400ULL) & 0xFFFFFFFFULL));
                UfsWrite32(Ext, UFSHCI_REG_UTMRLBAU, (ULONG)((Ext->UtrlPa.QuadPart + 0x400ULL) >> 32));
                UfsWrite32(Ext, UFSHCI_REG_UTRLRSR, 1U);
                UfsWrite32(Ext, UFSHCI_REG_UTMRLRSR, 1U);
                UfsDmaBarrier();
                {
                    UFSHCI_UTRD *UtrdF = (UFSHCI_UTRD *)((PUCHAR)Ext->Utrl + 31U * sizeof(UFSHCI_UTRD));
                    UfsZeroUncached(FUcd, sizeof(*FUcd));
                    UfsZeroUncached(UtrdF, sizeof(*UtrdF));
                    FUcd->Cmd.TransactionType = UPIU_TX_COMMAND;
                    FUcd->Cmd.Flags = UPIU_CMD_FLAGS_NONE;
                    FUcd->Cmd.Lun = 0;
                    FUcd->Cmd.TaskTag = 31;
                    UtrdF->Dw0 = UFS_UTRD_CT_UFS_STORAGE | UFS_UTRD_DD_NONE;
                    UtrdF->Dw2 = UFS_OCS_INVALID_VALUE;
                    UtrdF->Ucba = (ULONG)(Ext->UcdPa.QuadPart & 0xFFFFFFFFULL);
                    UtrdF->Ucbau = (ULONG)(Ext->UcdPa.QuadPart >> 32);
                    UtrdF->RespLength = (USHORT)sizeof(UFS_RESP_UPIU);
                    UtrdF->RespOffset = (USHORT)FIELD_OFFSET(UFS_UCD, Resp);
                    UtrdF->PrdtLength = 0;
                    UtrdF->PrdtOffset = 0;
                    UfsDmaBarrier();
                    UfsWrite32(Ext, UFSHCI_REG_IS, UfsRead32(Ext, UFSHCI_REG_IS));
                    UfsWrite32(Ext, UFSHCI_REG_UTRLDBR, 0x80000000U);
                    FullWait = 0;
                    while ((UfsRead32(Ext, UFSHCI_REG_UTRLDBR) & 0x80000000U) != 0U && FullWait < 50000U) {
                        StorPortStallExecution(10);
                        FullWait += 10;
                    }
                    FullIs = UfsRead32(Ext, UFSHCI_REG_IS);
                    UfsDmaBarrier();
                    UfsRegSetDword(L"FullDbr", UfsRead32(Ext, UFSHCI_REG_UTRLDBR));
                    UfsRegSetDword(L"FullIs", FullIs);
                    UfsRegSetDword(L"FullOcs", UtrdF->Dw2);
                    UfsRegSetDword(L"FullResp", (ULONG)FUcd->Resp.TransactionType | ((ULONG)FUcd->Resp.Response << 8) | ((ULONG)FUcd->Resp.Status << 16));
                }
            }
        }

    return SP_RETURN_FOUND;
}

static BOOLEAN
UfsHwInitialize(_In_ PVOID DeviceExtension)
{
    PZUMA_UFS_EXT Ext = (PZUMA_UFS_EXT)DeviceExtension;

    /* Record ABL's pre-existing standard UFSHCI state before modifying UTRLBA. */
    Ext->InitUtrlBa  = UfsRead32(Ext, UFSHCI_REG_UTRLBA);
    Ext->InitUtrlBaU = UfsRead32(Ext, UFSHCI_REG_UTRLBAU);
    Ext->InitUtrlRsr = UfsRead32(Ext, UFSHCI_REG_UTRLRSR);
    Ext->InitUtrlDbr = UfsRead32(Ext, UFSHCI_REG_UTRLDBR);
    Ext->InitAh8     = UfsRead32(Ext, 0x18U);
    Ext->DmaPaHi     = (ULONG)(Ext->DmaPa.QuadPart >> 32);

    /* Keep polling-only for v1: mask UFS interrupts and clear stale status bits. */
    UfsWrite32(Ext, UFSHCI_REG_IE, 0x71EF5U);
    UfsWrite32(Ext, UFSHCI_REG_IS, UfsRead32(Ext, UFSHCI_REG_IS));

    /* Point UTRL to our DMA buffer without resetting the controller or link. */
    UfsWrite32(Ext, UFSHCI_REG_UTRLRSR, 0U);
    {
        ULONG W = 0;
        while ((UfsRead32(Ext, UFSHCI_REG_UTRLRSR) & 1U) != 0U && W < 10000U) {
            StorPortStallExecution(1);
            W++;
        }
    }
    UfsWrite32(Ext, UFSHCI_REG_UTRLBA, (ULONG)(Ext->UtrlPa.QuadPart & 0xFFFFFFFFULL));
    UfsWrite32(Ext, UFSHCI_REG_UTRLBAU, (ULONG)(Ext->DmaPa.QuadPart >> 32));
    UfsDmaBarrier();
    UfsWrite32(Ext, UFSHCI_REG_UTRLRSR, 1U);
    UfsWrite32(Ext, UFSHCI_REG_UTMRLRSR, 1U);

    Ext->Hcs = UfsRead32(Ext, UFSHCI_REG_HCS);
    Ext->HwReady = ((Ext->Hcs & UFSHCI_HCS_DP) != 0U) &&
                   ((Ext->Hcs & UFSHCI_HCS_UTRLRDY) != 0U);
    Ext->UtrlBaRb  = UfsRead32(Ext, UFSHCI_REG_UTRLBA);
    Ext->UtrlBaURb = UfsRead32(Ext, UFSHCI_REG_UTRLBAU);
    Ext->UtrlRsrRb = UfsRead32(Ext, UFSHCI_REG_UTRLRSR);
    Ext->UtrlDbrRb = UfsRead32(Ext, UFSHCI_REG_UTRLDBR);
    UfsScheduleTelemetry(Ext);

    ZU_LOG("HwInitialize ready=%u HCS=0x%08x UTRLPA=0x%llx",
           Ext->HwReady ? 1U : 0U, Ext->Hcs, (ULONGLONG)Ext->UtrlPa.QuadPart);
    return Ext->HwReady;
}

static BOOLEAN
UfsHwStartIo(
    _In_ PVOID               DeviceExtension,
    _In_ PSCSI_REQUEST_BLOCK Srb)
{
    PZUMA_UFS_EXT Ext = (PZUMA_UFS_EXT)DeviceExtension;

    switch (Srb->Function) {
    case SRB_FUNCTION_EXECUTE_SCSI: {
        UCHAR Op = (Srb->CdbLength > 0) ? Srb->Cdb[0] : 0;

        Ext->CmdCount++;
        Ext->LastOp = Op;
        Ext->LastLun = Srb->Lun;

        if (!Ext->HwReady) {
            Srb->SrbStatus = SRB_STATUS_NO_DEVICE;
            break;
        }
        if (Srb->PathId != 0 || Srb->TargetId != 0 || Srb->Lun >= UFS_MAX_LUNS) {
            Srb->SrbStatus = SRB_STATUS_SELECTION_TIMEOUT;
            break;
        }

        /* Strictly read-only: refuse all write/modify commands with DATA PROTECT. */
        if (UfsIsWriteLikeOpcode(Op)) {
            Ext->WritesBlocked++;
            UfsSetSenseData(Srb, SCSI_SENSE_DATA_PROTECT, 0x27, 0x00);
            break;
        }

        /* SYNCHRONIZE CACHE is a safe no-op in read-only mode. */
        if (Op == 0x35 || Op == 0x91) {
            Srb->ScsiStatus = SCSISTAT_GOOD;
            Srb->SrbStatus = SRB_STATUS_SUCCESS;
            break;
        }

        UfsExecuteReadOnlyCommand(Ext, Srb);
        break;
    }
    case SRB_FUNCTION_FLUSH:
    case SRB_FUNCTION_SHUTDOWN:
        Srb->ScsiStatus = SCSISTAT_GOOD;
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        break;

    case SRB_FUNCTION_RESET_BUS:
    case SRB_FUNCTION_RESET_LOGICAL_UNIT:
    case SRB_FUNCTION_RESET_DEVICE:
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        break;

    default:
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        break;
    }

    StorPortNotification(RequestComplete, Ext, Srb);
    if (Ext->CmdCount <= 2 || (Ext->ReadErrors == 1) || (Ext->ReadsOk == 1)) {
        UfsScheduleTelemetry(Ext);
    }
    return TRUE;
}

static BOOLEAN
UfsHwInterrupt(_In_ PVOID DeviceExtension)
{
    UNREFERENCED_PARAMETER(DeviceExtension);
    return FALSE;
}

static BOOLEAN
UfsHwResetBus(_In_ PVOID DeviceExtension, _In_ ULONG PathId)
{
    UNREFERENCED_PARAMETER(DeviceExtension);
    UNREFERENCED_PARAMETER(PathId);
    return TRUE;
}

static SCSI_ADAPTER_CONTROL_STATUS
UfsHwAdapterControl(
    _In_ PVOID                     DeviceExtension,
    _In_ SCSI_ADAPTER_CONTROL_TYPE ControlType,
    _In_ PVOID                     Parameters)
{
    PZUMA_UFS_EXT Ext = (PZUMA_UFS_EXT)DeviceExtension;

    switch (ControlType) {
    case ScsiQuerySupportedControlTypes: {
        PSCSI_SUPPORTED_CONTROL_TYPE_LIST List = (PSCSI_SUPPORTED_CONTROL_TYPE_LIST)Parameters;
        if (List->MaxControlType > ScsiStopAdapter) {
            List->SupportedTypeList[ScsiStopAdapter] = TRUE;
        }
        if (List->MaxControlType > ScsiRestartAdapter) {
            List->SupportedTypeList[ScsiRestartAdapter] = TRUE;
        }
        return ScsiAdapterControlSuccess;
    }
    case ScsiStopAdapter:
        UfsFlushTelemetry(Ext);
        if (Ext->WorkItem != NULL) {
            StorPortFreeWorker(Ext, Ext->WorkItem);
            Ext->WorkItem = NULL;
        }
        UfsWrite32(Ext, UFSHCI_REG_UTRLRSR, 0U);
        Ext->HwReady = FALSE;
        return ScsiAdapterControlSuccess;

    case ScsiRestartAdapter:
        return UfsHwInitialize(Ext) ? ScsiAdapterControlSuccess : ScsiAdapterControlUnsuccessful;

    default:
        return ScsiAdapterControlUnsuccessful;
    }
}

ULONG
DriverEntry(
    _In_ PVOID DriverObject,
    _In_ PVOID RegistryPath)
{
    HW_INITIALIZATION_DATA InitData;

    RtlZeroMemory(&InitData, sizeof(InitData));
    InitData.HwInitializationDataSize = sizeof(HW_INITIALIZATION_DATA);
    InitData.AdapterInterfaceType = InterfaceTypeUndefined;
    InitData.HwFindAdapter = UfsHwFindAdapter;
    InitData.HwInitialize = UfsHwInitialize;
    InitData.HwStartIo = UfsHwStartIo;
    InitData.HwInterrupt = UfsHwInterrupt;
    InitData.HwResetBus = UfsHwResetBus;
    InitData.HwAdapterControl = UfsHwAdapterControl;
    InitData.DeviceExtensionSize = sizeof(ZUMA_UFS_EXT);
    InitData.NumberOfAccessRanges = 1;
    InitData.MapBuffers = STOR_MAP_ALL_BUFFERS_INCLUDING_READ_WRITE;
    InitData.NeedPhysicalAddresses = TRUE;
    InitData.TaggedQueuing = FALSE;
    InitData.AutoRequestSense = TRUE;
    InitData.MultipleRequestPerLu = FALSE;
    InitData.FeatureSupport =
        STOR_FEATURE_SET_ADAPTER_INTERFACE_TYPE |
        STOR_FEATURE_ADAPTER_NOT_REQUIRE_IO_PORT;
    InitData.SrbTypeFlags = SRB_TYPE_FLAG_SCSI_REQUEST_BLOCK;
    InitData.AddressTypeFlags = ADDRESS_TYPE_FLAG_BTL8;

    UfsRegSetDword(L"Stage", 0);
    ZU_LOG("DriverEntry (strictly read-only UFSHCI v1)");
    {
        ULONG Ret = StorPortInitialize(DriverObject, RegistryPath, &InitData, NULL);
        UfsRegSetDword(L"InitRet", Ret);
        return Ret;
    }
}
