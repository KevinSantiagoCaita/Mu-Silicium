// SPDX-License-Identifier: MIT
// zuma_disp.h: Google Pixel 8 (Tensor G3 / shiba) GOP display output backend for rk3588gpu.sys.
// Guarded by #ifdef ZUMA_MALI_G715 and runtime registry DWORD Parameters\ZumaDisplay.

#pragma once

#include <ntddk.h>
#include <dispmprt.h>

#ifdef ZUMA_MALI_G715

struct _GPU_DEVICE;

#define ZUMA_DISP_SLOT_COUNT      64u
#define ZUMA_DISP_CHILD_UID       0u
#define ZUMA_DISP_SOURCE_ID       0u
#define ZUMA_DISP_FALLBACK_PA     0xFAC00000ULL
#define ZUMA_DISP_FALLBACK_W      1080u
#define ZUMA_DISP_FALLBACK_H      2400u
#define ZUMA_DISP_FALLBACK_PITCH  (ZUMA_DISP_FALLBACK_W * 4u)
#define ZUMA_DISP_REFRESH_HZ      120u
#define ZUMA_DISP_VSYNC_100NS     (-83333LL)   /* 8.3333 ms relative due time */
#define ZUMA_DISP_VSYNC_MS        83333LL      /* 100 ns units for ExSetTimer period */

typedef struct _ZUMA_DISP_SLOT {
  ULONG64 OffsetBytes;
  SIZE_T  SizeBytes;
  PMDL    Mdl;
  ULONG   MdlOffsetBytes;
  PVOID   KernelVa;
  BOOLEAN Active;
  ULONG   MapSeq;
  HANDLE  hAllocation;
} ZUMA_DISP_SLOT;

typedef struct _ZUMA_DISP_ALLOC_INFO {
  ULONG   Width;
  ULONG   Height;
  ULONG   Pitch;
  ULONG   Layout;
  ULONG   ResSeg;
  ULONG64 Size;
  ULONG64 ResAddr;
  LONG    Resident;
} ZUMA_DISP_ALLOC_INFO, *PZUMA_DISP_ALLOC_INFO;

typedef struct _ZUMA_DISP {
  struct _GPU_DEVICE       *Dev;
  BOOLEAN                   Enabled;
  BOOLEAN                   Visible;
  BOOLEAN                   Stopping;
  DXGK_DISPLAY_INFORMATION  PostInfo;
  PHYSICAL_ADDRESS          FbPhys;
  PVOID                     FbVa;
  SIZE_T                    FbSize;
  ULONG                     Width;
  ULONG                     Height;
  ULONG                     Pitch;

  /* Hardware DECON0 + DPUF0.L0 double-buffer & zero-copy Segment 2 scanout pool */
  PUCHAR                    DeconVa;
  PUCHAR                    DppL0Va;
  PVOID                     BackFbVa;
  PHYSICAL_ADDRESS          BackFbPhys;
  ULONG                     FrontBuf;
  BOOLEAN                   HwFlipEnabled;
  PVOID                     ScanPoolVa;
  PHYSICAL_ADDRESS          ScanPoolPhys;
  SIZE_T                    ScanPoolSize;
  volatile LONG             ZeroCopyFlips;

  /* DSIM0 OLED brightness control (google-shoreline DCS 0x51) */
  PUCHAR                    DsimVa;
  UCHAR                     BrightnessLevel;

  /* Hardware DECON0 VSync IRQ (GSIV 275 frame_start / 273 extra TE_RISE) */
  BOOLEAN                   HaveHwVsyncIrq;
  volatile LONG             HwVsyncIrqCount;

  /* Persistent ACPM DVFS channel 0 state (idle/active dynamic scaling) */
  PUCHAR                    AcpmSramVa;
  PUCHAR                    AcpmMboxVa;
  ULONG                     AcpmCh0Desc;
  ULONG                     AcpmSeq;
  volatile LONG             AcpmBoosted;
  LONGLONG                  AcpmLastActiveQpc;
  LONG                      AcpmLastFlipSeen;

  /* Aperture segment 1 MDL mappings (PASSIVE_LEVEL, protected by SlotLock) */
  FAST_MUTEX                SlotLock;
  ZUMA_DISP_SLOT            Slots[ZUMA_DISP_SLOT_COUNT];

  /* Flip pipeline (DIRQL producer -> DPC -> high-priority worker thread) */
  volatile LONG64           PendingOffset;
  volatile LONG64           ActivePrimaryAddr;
  volatile LONG             PendingSeq;
  LONG                      FlippedSeq;
  KDPC                      FlipDpc;
  KEVENT                    FlipEvent;
  KEVENT                    StopEvent;
  PKTHREAD                  FlipThread;
  HANDLE                    FlipThreadHandle;

  /* Primary allocation handle from the latest MPO3 flip */
  volatile LONG64           ActiveAlloc;

  /* Connector-change queue: one pending MonitorStatusConnected entry */
  volatile LONG             CchgPending;
  volatile LONG             CchgPendingStatus;
  volatile LONG             CchgNextId;

  /* 60 Hz VSync software timer */
  PEX_TIMER                 VsyncTimer;
  volatile LONG             VsyncEnabled;
  LARGE_INTEGER             StartQpc;
  LARGE_INTEGER             QpcFreq;

  /* Diagnostics */
  volatile LONG             FlipCount;
  volatile LONG             CopyCount;
  volatile LONG             CopyMissCount;
  volatile LONG             VsyncCount;
  volatile LONG             MapCount;
  volatile LONG             UnmapCount;
  volatile LONG             MapCounter;
} ZUMA_DISP, *PZUMA_DISP;

/* Load-time registry switch: HKLM\SYSTEM\CurrentControlSet\Services\rk3588gpu\Parameters\ZumaDisplay */
BOOLEAN ZumaDispWantedAtLoad(_In_ PUNICODE_STRING RegistryPath);
BOOLEAN ZumaDispIsEnabledAtLoad(VOID);
NTSTATUS RkgAllocQueryZuma(_In_opt_ HANDLE hAllocation, _In_opt_ struct _GPU_DEVICE *Dev,
                           _Out_ PZUMA_DISP_ALLOC_INFO Info);

/* Hook Display DDIs into DRIVER_INITIALIZATION_DATA during DriverEntry */
VOID ZumaDispHookDdi(_Inout_ PDRIVER_INITIALIZATION_DATA Init);

/* Lifecycle called from StartDevice / StopDevice */
NTSTATUS ZumaDispStart(_Inout_ struct _GPU_DEVICE *Dev,
                       _Out_ PULONG NumberOfVideoPresentSources,
                       _Out_ PULONG NumberOfChildren);
VOID ZumaDispStop(_Inout_ struct _GPU_DEVICE *Dev);

/* Paging hook for MAP/UNMAP_APERTURE_SEGMENT (Segment 1) */
VOID ZumaDispPagingAperture(_Inout_ struct _GPU_DEVICE *Dev,
                            _In_ const DXGKARG_BUILDPAGINGBUFFER *A,
                            _In_ BOOLEAN IsMap);

/* Optional kick from DxgkDdiPresent */
VOID ZumaDispNotifyPresent(_Inout_ struct _GPU_DEVICE *Dev);

/* Stop and join the async Blt copy thread before driver unload */
VOID ZumaDispBltStop(VOID);

/* Routed child / monitor / interrupt DDIs */
NTSTATUS ZumaDispQueryChildRelations(_In_ CONST PVOID MiniportDeviceContext,
                                     _Inout_updates_bytes_(ChildRelationsSize) PDXGK_CHILD_DESCRIPTOR ChildRelations,
                                     _In_ ULONG ChildRelationsSize);
NTSTATUS ZumaDispQueryChildStatus(_In_ CONST PVOID MiniportDeviceContext,
                                  _Inout_ PDXGK_CHILD_STATUS ChildStatus,
                                  _In_ BOOLEAN NonDestructiveOnly);
NTSTATUS ZumaDispQueryDeviceDescriptor(_In_ CONST PVOID MiniportDeviceContext,
                                       _In_ ULONG ChildUid,
                                       _Inout_ PDXGK_DEVICE_DESCRIPTOR DeviceDescriptor);
NTSTATUS ZumaDispControlInterrupt(_In_ CONST HANDLE hAdapter,
                                  _In_ CONST DXGK_INTERRUPT_TYPE InterruptType,
                                  _In_ BOOLEAN EnableInterrupt);
NTSTATUS ZumaDispQueryBrightnessInterface(_In_ struct _GPU_DEVICE *Dev,
                                          _In_ PQUERY_INTERFACE QueryInterface);
BOOLEAN ZumaDispIsr(_In_ struct _GPU_DEVICE *Dev);

#endif /* ZUMA_MALI_G715 */
