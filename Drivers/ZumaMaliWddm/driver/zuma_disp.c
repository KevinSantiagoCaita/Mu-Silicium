// SPDX-License-Identifier: MIT
// zuma_disp.c: Google Pixel 8 (Tensor G3 / shiba) GOP display output backend for rk3588gpu.sys.
//
// Owns the UEFI GOP framebuffer (0xFAC00000 or acquired via DxgkCbAcquirePostDisplayOwnership),
// exposes a single 1080x2400@60Hz internal display output (Source 0 -> Target 1), tracks
// Segment 1 aperture MDL mappings from BuildPagingBuffer, copies frames to Write-Combined
// GOP memory from a high-priority PASSIVE_LEVEL worker thread, and generates 60 Hz VSync.

#include "rk3588gpu.h"
#include "zuma_disp.h"

#ifdef ZUMA_MALI_G715

#define ZUMA_DISP_TAG 'DmuZ'

static BOOLEAN gZumaDisplayAtLoad = FALSE;

BOOLEAN
ZumaDispIsEnabledAtLoad (VOID)
{
  return gZumaDisplayAtLoad;
}

BOOLEAN
ZumaDispWantedAtLoad (_In_ PUNICODE_STRING RegistryPath)
{
  UNICODE_STRING    ParamSubKey = RTL_CONSTANT_STRING(L"Parameters");
  UNICODE_STRING    ValName = RTL_CONSTANT_STRING(L"ZumaDisplay");
  OBJECT_ATTRIBUTES Oa;
  HANDLE            SvcKey = NULL;
  HANDLE            ParamKey = NULL;
  UCHAR             Buf[sizeof(KEY_VALUE_PARTIAL_INFORMATION) + sizeof(ULONG)];
  ULONG             RetLen = 0;
  NTSTATUS          St;

  gZumaDisplayAtLoad = FALSE;
  if (RegistryPath == NULL || RegistryPath->Buffer == NULL || RegistryPath->Length == 0) {
    return FALSE;
  }

  InitializeObjectAttributes(&Oa, RegistryPath, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, NULL, NULL);
  St = ZwOpenKey(&SvcKey, KEY_READ, &Oa);
  if (!NT_SUCCESS(St)) {
    return FALSE;
  }

  InitializeObjectAttributes(&Oa, &ParamSubKey, OBJ_CASE_INSENSITIVE | OBJ_KERNEL_HANDLE, SvcKey, NULL);
  St = ZwOpenKey(&ParamKey, KEY_READ, &Oa);
  ZwClose(SvcKey);
  if (!NT_SUCCESS(St)) {
    return FALSE;
  }

  RtlZeroMemory(Buf, sizeof(Buf));
  St = ZwQueryValueKey(ParamKey, &ValName, KeyValuePartialInformation, Buf, sizeof(Buf), &RetLen);
  ZwClose(ParamKey);
  if (NT_SUCCESS(St)) {
    PKEY_VALUE_PARTIAL_INFORMATION Info = (PKEY_VALUE_PARTIAL_INFORMATION)Buf;
    if (Info->Type == REG_DWORD && Info->DataLength == sizeof(ULONG)) {
      ULONG Val = *(const ULONG *)Info->Data;
      if (Val != 0) {
        gZumaDisplayAtLoad = TRUE;
      }
    }
  }

  GpuLog('I', "zumadisp: Parameters\\ZumaDisplay = %u", (ULONG)gZumaDisplayAtLoad);
  return gZumaDisplayAtLoad;
}

/* ---- Helpers ---- */

static VOID
ZumaDispFillVideoSignal (_In_ PZUMA_DISP Disp, _Out_ D3DKMDT_VIDEO_SIGNAL_INFO *Sig)
{
  ULONG W = Disp->Width;
  ULONG H = Disp->Height;
  ULONG VTotal = H + 20u;
  ULONG HTotal = W + 40u;

  RtlZeroMemory(Sig, sizeof(*Sig));
  Sig->VideoStandard = D3DKMDT_VSS_OTHER;
  Sig->TotalSize.cx = (LONG)HTotal;
  Sig->TotalSize.cy = (LONG)VTotal;
  Sig->ActiveSize.cx = (LONG)W;
  Sig->ActiveSize.cy = (LONG)H;
  Sig->VSyncFreq.Numerator = ZUMA_DISP_REFRESH_HZ;
  Sig->VSyncFreq.Denominator = 1u;
  Sig->HSyncFreq.Numerator = VTotal * ZUMA_DISP_REFRESH_HZ;
  Sig->HSyncFreq.Denominator = 1u;
  Sig->PixelRate = (SIZE_T)((ULONG64)HTotal * (ULONG64)VTotal * (ULONG64)ZUMA_DISP_REFRESH_HZ);
  Sig->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
}

/* ---- DPC & Worker ---- */

static VOID
ZumaDispFlipDpc (_In_ PKDPC Dpc, _In_opt_ PVOID DeferredContext, _In_opt_ PVOID SystemArgument1, _In_opt_ PVOID SystemArgument2)
{
  PZUMA_DISP Disp = (PZUMA_DISP)DeferredContext;
  UNREFERENCED_PARAMETER(Dpc);
  UNREFERENCED_PARAMETER(SystemArgument1);
  UNREFERENCED_PARAMETER(SystemArgument2);
  if (Disp != NULL) {
    KeSetEvent(&Disp->FlipEvent, IO_NO_INCREMENT, FALSE);
  }
}

static VOID
ZumaDispCopyFrame (_Inout_ PZUMA_DISP Disp, _In_ ULONG64 OffsetBytes)
{
  SIZE_T        FrameBytes;
  ULONG         RowBytes;
  ULONG         SrcPitch = 0;
  PUCHAR        SrcBase = NULL;
  PUCHAR        DstBase;
  HANDLE        SrcAlloc = NULL;
  PMDL          SrcMdl = NULL;
  ULONG         i;
  LARGE_INTEGER T0, T1;

  if (Disp->FbVa == NULL || !Disp->Visible || OffsetBytes == (ULONG64)-1LL) {
    return;
  }

  RowBytes = Disp->Width * 4u;
  FrameBytes = (SIZE_T)RowBytes * (SIZE_T)Disp->Height;

  ExAcquireFastMutex(&Disp->SlotLock);
  for (i = 0; i < ZUMA_DISP_SLOT_COUNT; i++) {
    ZUMA_DISP_SLOT *S = &Disp->Slots[i];
    if (!S->Active || S->KernelVa == NULL) {
      continue;
    }
    if (OffsetBytes >= S->OffsetBytes) {
      ULONG64 Delta = OffsetBytes - S->OffsetBytes;
      if (Delta < (ULONG64)S->SizeBytes) {
        ZUMA_DISP_ALLOC_INFO Ai;
        ULONG CandPitch = RowBytes;
        ULONG64 Needed;
        if (S->hAllocation != NULL && NT_SUCCESS(RkgAllocQueryZuma(S->hAllocation, Disp->Dev, &Ai))) {
          if (Ai.Pitch >= RowBytes && Ai.Pitch <= 64u * 1024u) {
            CandPitch = Ai.Pitch;
          }
        }
        Needed = (ULONG64)(Disp->Height - 1u) * (ULONG64)CandPitch + (ULONG64)RowBytes;
        if (Delta + Needed <= (ULONG64)S->SizeBytes) {
          SrcBase = (PUCHAR)S->KernelVa + Delta;
          SrcPitch = CandPitch;
          SrcAlloc = S->hAllocation;
          SrcMdl = S->Mdl;
          break;
        }
        /* Fallback: accept if slot covers at least one scanline-packed frame */
        if (Delta + (ULONG64)FrameBytes <= (ULONG64)S->SizeBytes) {
          SrcBase = (PUCHAR)S->KernelVa + Delta;
          SrcPitch = RowBytes;
          SrcAlloc = S->hAllocation;
          SrcMdl = S->Mdl;
          break;
        }
      }
    }
  }

  if (SrcBase != NULL) {
    LONG Copies;
    ULONG y;
    ULONG64 CopyUs = 0;
    ULONG TargetPa32 = 0;
    BOOLEAN DoHwFlip = (Disp->HwFlipEnabled && Disp->BackFbVa != NULL && Disp->DeconVa != NULL && Disp->DppL0Va != NULL);
    LARGE_INTEGER Tf;
    ULONG64 FlushUs = 0;
    T0 = KeQueryPerformanceCounter(NULL);
    if (SrcMdl != NULL) {
      KeFlushIoBuffers(SrcMdl, TRUE, TRUE);
    }
    Tf = KeQueryPerformanceCounter(NULL);
    if (DoHwFlip && Disp->FrontBuf == 0u) {
      DstBase = (PUCHAR)Disp->BackFbVa;
      TargetPa32 = Disp->BackFbPhys.LowPart;
    } else {
      DstBase = (PUCHAR)Disp->FbVa;
      TargetPa32 = Disp->FbPhys.LowPart;
    }
    if (SrcPitch == Disp->Pitch && Disp->Pitch == RowBytes) {
      RtlCopyMemory(DstBase, SrcBase, (SIZE_T)RowBytes * (SIZE_T)Disp->Height);
    } else {
      for (y = 0; y < Disp->Height; y++) {
        RtlCopyMemory(DstBase + (SIZE_T)y * Disp->Pitch,
                      SrcBase + (SIZE_T)y * SrcPitch,
                      RowBytes);
      }
    }
    KeMemoryBarrier();
    if (DoHwFlip) {
      ULONG ShdBefore = 0, ShdAfter = 0;
      WRITE_REGISTER_ULONG((PULONG)(Disp->DppL0Va + 0x0040), TargetPa32);
      WRITE_REGISTER_ULONG((PULONG)(Disp->DeconVa + 0x0050), (1u << 31) | (1u << 5));
      Disp->FrontBuf ^= 1u;
      Copies = InterlockedIncrement(&Disp->CopyCount);
      if (Copies <= 12 || (Copies % 300) == 0) {
        ShdBefore = READ_REGISTER_ULONG((PULONG)(Disp->DppL0Va + 0x0040));
        ShdAfter = READ_REGISTER_ULONG((PULONG)(Disp->DppL0Va + 0x0440));
        GpuLog('I', "decon0.hwflip #%ld target=0x%08x reg=0x%08x shd=0x%08x front=%u",
               Copies, TargetPa32, ShdBefore, ShdAfter, Disp->FrontBuf);
      }
    } else {
      Copies = InterlockedIncrement(&Disp->CopyCount);
    }
    T1 = KeQueryPerformanceCounter(NULL);
    if (Disp->QpcFreq.QuadPart > 0) {
      FlushUs = (ULONG64)(((Tf.QuadPart - T0.QuadPart) * 1000000LL) / Disp->QpcFreq.QuadPart);
      CopyUs = (ULONG64)(((T1.QuadPart - Tf.QuadPart) * 1000000LL) / Disp->QpcFreq.QuadPart);
    }
    if (Copies <= 12 || (Copies % 300) == 0) {
      GpuLog('I', "zumadisp: copy #%ld off=0x%llx alloc=%p srcPitch=%u dstPitch=%u flushUs=%llu copyUs=%llu hwflip=%u",
             Copies, OffsetBytes, SrcAlloc, SrcPitch, Disp->Pitch, FlushUs, CopyUs, DoHwFlip ? 1u : 0u);
    }
  } else {
    LONG Miss = InterlockedIncrement(&Disp->CopyMissCount);
    if (Miss <= 8 || (Miss % 256) == 0) {
      GpuLog('W', "zumadisp: copy miss #%ld offset=0x%llx (no matching aperture slot)", Miss, OffsetBytes);
    }
  }
  ExReleaseFastMutex(&Disp->SlotLock);
}

static VOID
ZumaDispCopyLatestFrame (_Inout_ PZUMA_DISP Disp)
{
  SIZE_T  FrameBytes;
  ULONG   RowBytes;
  PUCHAR  SrcBase = NULL;
  ULONG   BestSeq = 0;
  ULONG   i;
  LONG    Copies;

  if (Disp->FbVa == NULL) {
    return;
  }
  RowBytes = Disp->Width * 4u;
  FrameBytes = (SIZE_T)RowBytes * (SIZE_T)Disp->Height;

  ExAcquireFastMutex(&Disp->SlotLock);
  for (i = 0; i < ZUMA_DISP_SLOT_COUNT; i++) {
    ZUMA_DISP_SLOT *S = &Disp->Slots[i];
    if (S->Active && S->KernelVa != NULL && S->SizeBytes >= FrameBytes && S->MapSeq > BestSeq) {
      BestSeq = S->MapSeq;
      SrcBase = (PUCHAR)S->KernelVa;
    }
  }
  if (SrcBase != NULL) {
    PUCHAR DstBase = (PUCHAR)Disp->FbVa;
    ULONG  y;
    for (y = 0; y < Disp->Height; y++) {
      RtlCopyMemory(DstBase + (SIZE_T)y * Disp->Pitch,
                    SrcBase + (SIZE_T)y * RowBytes, RowBytes);
    }
    KeMemoryBarrier();
    Copies = InterlockedIncrement(&Disp->CopyCount);
    if (Copies <= 4 || (Copies % 600) == 0) {
      GpuLog('I', "zumadisp: direct copy #%ld from slot seq %u", Copies, BestSeq);
    }
  }
  ExReleaseFastMutex(&Disp->SlotLock);
}

static BOOLEAN
ZumaDispReadPfnBytes (_In_ PPFN_NUMBER Pfn, _In_ ULONG64 ByteOffset, _Out_writes_bytes_(Len) PVOID Dst, _In_ ULONG Len)
{
  ULONG64 PageIndex = ByteOffset >> PAGE_SHIFT;
  ULONG   PageOff = (ULONG)(ByteOffset & (PAGE_SIZE - 1u));

  while (Len != 0) {
    ULONG Chunk = PAGE_SIZE - PageOff;
    MM_COPY_ADDRESS Src;
    SIZE_T Done = 0;
    if (Chunk > Len) { Chunk = Len; }
    RtlZeroMemory(&Src, sizeof(Src));
    Src.PhysicalAddress.QuadPart = (LONGLONG)(((ULONG64)Pfn[PageIndex] << PAGE_SHIFT) + PageOff);
    if (!NT_SUCCESS(MmCopyMemory(Dst, Src, Chunk, MM_COPY_MEMORY_PHYSICAL, &Done)) || Done != Chunk) {
      return FALSE;
    }
    Dst = (PUCHAR)Dst + Chunk;
    Len -= Chunk;
    PageIndex++;
    PageOff = 0;
  }
  return TRUE;
}

static VOID
ZumaDispCopyActiveAllocFrame (_Inout_ PZUMA_DISP Disp)
{
  HANDLE  Active = (HANDLE)(ULONG_PTR)InterlockedCompareExchange64(&Disp->ActiveAlloc, 0, 0);
  SIZE_T  FrameBytes;
  ULONG   RowBytes;
  PUCHAR  SrcBase = NULL;
  PMDL    SrcMdl = NULL;
  ULONG64 SrcMdlOff = 0;
  SIZE_T  SrcSize = 0;
  HANDLE  SrcAlloc = NULL;
  ULONG   i;
  static volatile LONG CopyLog = 0;
  static volatile LONG MissLog = 0;

  if (Active == NULL || Disp->FbVa == NULL) {
    return;
  }
  RowBytes = Disp->Width * 4u;
  FrameBytes = (SIZE_T)RowBytes * (SIZE_T)Disp->Height;

  ExAcquireFastMutex(&Disp->SlotLock);
  for (i = 0; i < ZUMA_DISP_SLOT_COUNT; i++) {
    ZUMA_DISP_SLOT *S = &Disp->Slots[i];
    if (S->Active && S->KernelVa != NULL && S->hAllocation == Active && S->OffsetBytes == 0 &&
        S->SizeBytes >= FrameBytes) {
      SrcBase = (PUCHAR)S->KernelVa;
      SrcMdl = S->Mdl;
      SrcMdlOff = S->MdlOffsetBytes;
      SrcSize = S->SizeBytes;
      SrcAlloc = S->hAllocation;
      break;
    }
  }
  if (SrcBase == NULL) {
    LONG N = InterlockedIncrement(&MissLog);
    ZUMA_DISP_ALLOC_INFO Ai;
    NTSTATUS QSt = RkgAllocQueryZuma(Active, Disp->Dev, &Ai);
    if (N <= 8 || (N % 600) == 0) {
      ULONG  j, Act = 0;
      for (j = 0; j < ZUMA_DISP_SLOT_COUNT; j++) {
        if (Disp->Slots[j].Active) { Act++; }
      }
      GpuLog('W', "zumadisp: active copy miss #%ld active=%p st=0x%08x %ux%u pitch=%u seg=%u res=0x%llx resaddr=0x%llx size=%llu activeSlots=%lu",
             N, Active, QSt, Ai.Width, Ai.Height, Ai.Pitch, Ai.ResSeg, (ULONGLONG)Ai.Resident,
             Ai.ResAddr, (ULONGLONG)Ai.Size, Act);
      for (j = 0; j < ZUMA_DISP_SLOT_COUNT && j < 16; j++) {
        if (Disp->Slots[j].Active) {
          GpuLog('I', "zumadisp: slot[%lu] alloc=%p size=0x%Ix va=%p mdl=%p",
                 j, Disp->Slots[j].hAllocation, Disp->Slots[j].SizeBytes,
                 Disp->Slots[j].KernelVa, Disp->Slots[j].Mdl);
        }
      }
    }
    ExReleaseFastMutex(&Disp->SlotLock);
    return;
  }

  {
    ULONG  y;
    ULONG  CachedF = 0, CachedM = 0, PhysF = 0, PhysM = 0;
    ULONG  Pitch = (Disp->Pitch >= RowBytes) ? Disp->Pitch : RowBytes;
    PUCHAR RowBuf = NULL;
    BOOLEAN HavePhys = FALSE;
    if (Pitch < RowBytes || Pitch > 64u * 1024u) { Pitch = RowBytes; }
    if (SrcMdl != NULL) {
      PPFN_NUMBER Pfn = MmGetMdlPfnArray(SrcMdl);
      ULONG P = Pitch;
      ULONG64 StartPage = SrcMdlOff >> PAGE_SHIFT;
      ULONG64 Span = (ULONG64)(Disp->Height - 1u) * P + RowBytes + (SrcMdlOff & (PAGE_SIZE - 1u));
      ULONG Pages = (ULONG)((Span + PAGE_SIZE - 1u) >> PAGE_SHIFT);
      if (Pfn != NULL && Pages <= 4096u) {
        PPFN_NUMBER PfnBuf = (PPFN_NUMBER)ExAllocatePool2(POOL_FLAG_NON_PAGED, 4096u * sizeof(PFN_NUMBER), 'ZmdP');
        RowBuf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, RowBytes, 'ZmdC');
        if (PfnBuf != NULL && RowBuf != NULL) {
          RtlCopyMemory(PfnBuf, &Pfn[StartPage], (SIZE_T)Pages * sizeof(PFN_NUMBER));
          if (ZumaDispReadPfnBytes(PfnBuf, (ULONG64)(SrcMdlOff & (PAGE_SIZE - 1u)), RowBuf, RowBytes)) {
            PhysF = *(PULONG)RowBuf;
          }
          if (ZumaDispReadPfnBytes(PfnBuf, (ULONG64)(SrcMdlOff & (PAGE_SIZE - 1u)) + (ULONG64)(Disp->Height / 2) * Pitch,
                                   RowBuf, RowBytes)) {
            PhysM = *(PULONG)RowBuf;
          }
          HavePhys = TRUE;
        }
        if (PfnBuf != NULL) { ExFreePool(PfnBuf); }
        if (RowBuf != NULL) { ExFreePool(RowBuf); }
      }
    }
    CachedF = *(PULONG)SrcBase;
    CachedM = *(PULONG)(SrcBase + (SIZE_T)(Disp->Height / 2) * Pitch);
    for (y = 0; y < Disp->Height; y++) {
      RtlCopyMemory((PUCHAR)Disp->FbVa + (SIZE_T)y * Disp->Pitch,
                    SrcBase + (SIZE_T)y * Pitch, RowBytes);
    }
    KeMemoryBarrier();
    InterlockedIncrement(&Disp->CopyCount);
    {
      LONG N = InterlockedIncrement(&CopyLog);
      if (N <= 8 || (N % 300) == 0) {
        GpuLog('I', "zumadisp: alloc copy #%ld alloc=%p pitch=%u size=0x%Ix cached=%08x/%08x phys=%08x/%08x havePhys=%u",
               N, SrcAlloc, Pitch, SrcSize, CachedF, CachedM, PhysF, PhysM, (ULONG)HavePhys);
      }
    }
  }
  ExReleaseFastMutex(&Disp->SlotLock);
}

static VOID
ZumaDispApplyDvfsProfile (_Inout_ PZUMA_DISP Disp, _In_ BOOLEAN Active)
{
  static const struct { ULONG Dom; ULONG ActiveKhz; ULONG IdleKhz; const char *Name; } Clks[] = {
    { 0u,  3744000u, 1352000u, "MIF" },
    { 1u,  1066000u,  533000u, "INT" },
    { 2u,  1704000u, 1197000u, "CL0" },
    { 3u,  2367000u, 1572000u, "CL1" },
    { 4u,  2914000u, 1745000u, "CL2" },
    { 7u,   890000u,  445000u, "G3D1" },
    { 8u,   890000u,  445000u, "G3D0" },
    { 14u,  664000u,  400000u, "DISP" },
  };
  PUCHAR Sram = Disp->AcpmSramVa;
  PUCHAR Mbox = Disp->AcpmMboxVa;
  ULONG Ch0Desc = Disp->AcpmCh0Desc;
  ULONG TxFrontOff, TxBaseOff, RxRearOff, RxFrontOff, RxBaseOff, Qlen, Mlen, k;
  static volatile LONG LogCnt = 0;
  BOOLEAN Verbose;

  if (Sram == NULL || Mbox == NULL || Ch0Desc == 0u) {
    return;
  }
  TxFrontOff = READ_REGISTER_ULONG((PULONG)(Sram + Ch0Desc + 0x14u));
  TxBaseOff  = READ_REGISTER_ULONG((PULONG)(Sram + Ch0Desc + 0x18u));
  RxRearOff  = READ_REGISTER_ULONG((PULONG)(Sram + Ch0Desc + 0x28u));
  RxFrontOff = READ_REGISTER_ULONG((PULONG)(Sram + Ch0Desc + 0x2Cu));
  RxBaseOff  = READ_REGISTER_ULONG((PULONG)(Sram + Ch0Desc + 0x30u));
  Qlen       = READ_REGISTER_ULONG((PULONG)(Sram + Ch0Desc + 0x34u));
  Mlen       = READ_REGISTER_ULONG((PULONG)(Sram + Ch0Desc + 0x38u));
  if (Qlen == 0u || Qlen > 64u || Mlen < 16u || Mlen > 64u ||
      TxFrontOff >= 0x58000u || RxRearOff >= 0x58000u || RxFrontOff >= 0x58000u ||
      TxBaseOff + Qlen * Mlen > 0x58000u || RxBaseOff + Qlen * Mlen > 0x58000u) {
    return;
  }

  Verbose = (InterlockedIncrement(&LogCnt) <= 12);
  for (k = 0; k < ARRAYSIZE(Clks); k++) {
    ULONG Front = READ_REGISTER_ULONG((PULONG)(Sram + TxFrontOff));
    ULONG NextFront = (Front + 1u) % Qlen;
    ULONG Slot = TxBaseOff + Front * Mlen;
    ULONG TargetKhz = Active ? Clks[k].ActiveKhz : Clks[k].IdleKhz;
    ULONG Spin;
    BOOLEAN Ok = FALSE;

    WRITE_REGISTER_ULONG((PULONG)(Sram + Slot + 0x00u), Clks[k].Dom);
    WRITE_REGISTER_ULONG((PULONG)(Sram + Slot + 0x04u), TargetKhz);
    WRITE_REGISTER_ULONG((PULONG)(Sram + Slot + 0x08u), 0u); /* ACPM_DVFS_FREQ_REQ */
    WRITE_REGISTER_ULONG((PULONG)(Sram + Slot + 0x0Cu), (++Disp->AcpmSeq));
    KeMemoryBarrier();
    WRITE_REGISTER_ULONG((PULONG)(Sram + TxFrontOff), NextFront);
    KeMemoryBarrier();
    WRITE_REGISTER_ULONG((PULONG)(Mbox + 0x40u), 1u); /* INTGR1 bit 0 */
    for (Spin = 0; Spin < 2500u; Spin++) {
      ULONG RxF = READ_REGISTER_ULONG((PULONG)(Sram + RxFrontOff));
      ULONG RxR = READ_REGISTER_ULONG((PULONG)(Sram + RxRearOff));
      if (RxF != RxR) {
        ULONG RSlot = RxBaseOff + RxR * Mlen;
        ULONG R0 = READ_REGISTER_ULONG((PULONG)(Sram + RSlot + 0x00u));
        ULONG R1 = READ_REGISTER_ULONG((PULONG)(Sram + RSlot + 0x04u));
        WRITE_REGISTER_ULONG((PULONG)(Sram + RxRearOff), RxF);
        if (Verbose) {
          GpuLog('I', "zuma.dvfs: [%s] %s dom=%lu %lu kHz -> r0=0x%x r1=0x%x",
                 Active ? "ACTIVE" : "IDLE", Clks[k].Name, Clks[k].Dom, TargetKhz, R0, R1);
        }
        Ok = TRUE;
        break;
      }
      KeStallExecutionProcessor(20);
    }
    if (!Ok && Verbose) {
      GpuLog('W', "zuma.dvfs: [%s] %s dom=%lu %lu kHz -> TIMEOUT",
             Active ? "ACTIVE" : "IDLE", Clks[k].Name, Clks[k].Dom, TargetKhz);
    }
  }
  InterlockedExchange(&Disp->AcpmBoosted, Active ? 1 : 0);
}

static VOID
ZumaDispFlipWorker (_In_ PVOID Context)
{
  PZUMA_DISP Disp = (PZUMA_DISP)Context;
  PVOID      WaitObjs[2];

  LONGLONG   LastStatQpc = 0;

  KeSetPriorityThread(KeGetCurrentThread(), HIGH_PRIORITY);
  WaitObjs[0] = &Disp->FlipEvent;
  WaitObjs[1] = &Disp->StopEvent;

  for (;;) {
    LARGE_INTEGER Timeout;
    NTSTATUS St;

    Timeout.QuadPart = -166667LL; /* 16.67 ms */
    St = KeWaitForMultipleObjects(2, WaitObjs, WaitAny, Executive, KernelMode, FALSE, &Timeout, NULL);
    if (St == STATUS_WAIT_1 || Disp->Stopping) {
      break;
    }
    if (St == STATUS_WAIT_0) {
      LONG    Seq = InterlockedCompareExchange(&Disp->PendingSeq, 0, 0);
      LONG64  Off = InterlockedCompareExchange64(&Disp->PendingOffset, 0, 0);
      if (Seq != Disp->FlippedSeq) {
        Disp->FlippedSeq = Seq;
        if (Off >= 0) {
          ZumaDispCopyFrame(Disp, (ULONG64)Off);
        }
      }
    }
    if (Disp->QpcFreq.QuadPart > 0) {
      LARGE_INTEGER Now = KeQueryPerformanceCounter(NULL);
      /* Dynamic idle/active ACPM DVFS scaling (boost immediately on flip, cool down after 300ms idle) */
      if (Disp->AcpmCh0Desc != 0u) {
        LONG CurFlips = InterlockedCompareExchange(&Disp->FlipCount, 0, 0);
        if (CurFlips != Disp->AcpmLastFlipSeen) {
          Disp->AcpmLastFlipSeen = CurFlips;
          Disp->AcpmLastActiveQpc = Now.QuadPart;
          if (InterlockedCompareExchange(&Disp->AcpmBoosted, 0, 0) == 0) {
            ZumaDispApplyDvfsProfile(Disp, TRUE);
          }
        } else if (InterlockedCompareExchange(&Disp->AcpmBoosted, 0, 0) != 0 &&
                   Disp->AcpmLastActiveQpc > 0 &&
                   (((Now.QuadPart - Disp->AcpmLastActiveQpc) * 1000LL) / Disp->QpcFreq.QuadPart) >= 300LL) {
          ZumaDispApplyDvfsProfile(Disp, FALSE);
        }
      }
      if (LastStatQpc == 0 || (Now.QuadPart - LastStatQpc) >= Disp->QpcFreq.QuadPart) {
        ULONG Pa0 = (Disp->DppL0Va != NULL) ? READ_REGISTER_ULONG((PULONG)(Disp->DppL0Va + 0x0040u)) : 0u;
        ULONG Shd = (Disp->DppL0Va != NULL) ? READ_REGISTER_ULONG((PULONG)(Disp->DppL0Va + 0x0440u)) : 0u;
        ULONG ShdUp = (Disp->DeconVa != NULL) ? READ_REGISTER_ULONG((PULONG)(Disp->DeconVa + 0x0050u)) : 0u;
        LastStatQpc = Now.QuadPart;
        GpuLog('I', "zdisp.stat: vsync=%ld hwirq=%ld flips=%ld zc=%ld copy=%ld miss=%ld dvfs=%ld pa0=0x%08x shd=0x%08x shdup=0x%08x",
               InterlockedCompareExchange(&Disp->VsyncCount, 0, 0),
               InterlockedCompareExchange(&Disp->HwVsyncIrqCount, 0, 0),
               InterlockedCompareExchange(&Disp->FlipCount, 0, 0),
               InterlockedCompareExchange(&Disp->ZeroCopyFlips, 0, 0),
               InterlockedCompareExchange(&Disp->CopyCount, 0, 0),
               InterlockedCompareExchange(&Disp->CopyMissCount, 0, 0),
               InterlockedCompareExchange(&Disp->AcpmBoosted, 0, 0),
               Pa0, Shd, ShdUp);
      }
    }
  }

  PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- VSync Timer ---- */

static BOOLEAN
ZumaDispVsyncSyncRoutine (_In_ PVOID Context)
{
  PZUMA_DISP                 Disp = (PZUMA_DISP)Context;
  struct _GPU_DEVICE        *Dev = Disp->Dev;
  DXGKARGCB_NOTIFY_INTERRUPT_DATA Data;

  if (!Disp->Enabled || InterlockedCompareExchange(&Disp->VsyncEnabled, 0, 0) == 0) {
    return FALSE;
  }

  RtlZeroMemory(&Data, sizeof(Data));
  Data.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
  Data.CrtcVsync.VidPnTargetId = ZUMA_DISP_CHILD_UID;
  Data.CrtcVsync.PhysicalAddress.QuadPart = InterlockedCompareExchange64(&Disp->ActivePrimaryAddr, 0, 0);

  Dev->Iface.DxgkCbNotifyInterrupt(Dev->DxgkDeviceHandle, &Data);
  Dev->Iface.DxgkCbQueueDpc(Dev->DxgkDeviceHandle);
  InterlockedIncrement(&Disp->VsyncCount);
  return TRUE;
}

static VOID
ZumaDispVsyncTimerCallback (_In_ PEX_TIMER Timer, _In_opt_ PVOID Context)
{
  PZUMA_DISP          Disp = (PZUMA_DISP)Context;
  struct _GPU_DEVICE *Dev;
  BOOLEAN             Ret = FALSE;
  UNREFERENCED_PARAMETER(Timer);

  if (Disp == NULL || !Disp->Enabled || Disp->Stopping) {
    return;
  }
  if (InterlockedCompareExchange(&Disp->VsyncEnabled, 0, 0) == 0) {
    return;
  }
  Dev = Disp->Dev;
  if (Dev != NULL && Dev->DxgkDeviceHandle != NULL && Dev->Iface.DxgkCbSynchronizeExecution != NULL) {
    (VOID)Dev->Iface.DxgkCbSynchronizeExecution(Dev->DxgkDeviceHandle, ZumaDispVsyncSyncRoutine, Disp, 0, &Ret);
  }
}

/* ---- Paging Hook (Segment 1 Aperture) ---- */

VOID
ZumaDispPagingAperture (_Inout_ struct _GPU_DEVICE *Dev,
                        _In_ const DXGKARG_BUILDPAGINGBUFFER *A,
                        _In_ BOOLEAN IsMap)
{
  PZUMA_DISP Disp = (Dev != NULL) ? Dev->ZumaDisp : NULL;
  ULONG      i;

  if (Disp == NULL || !Disp->Enabled || A == NULL) {
    return;
  }

  if (IsMap) {
    ULONG64 OffsetBytes = (ULONG64)A->MapApertureSegment.OffsetInPages << PAGE_SHIFT;
    SIZE_T  SizeBytes = (SIZE_T)A->MapApertureSegment.NumberOfPages << PAGE_SHIFT;
    PMDL    Mdl = A->MapApertureSegment.pMdl;
    ULONG   MdlOffPages = (ULONG)A->MapApertureSegment.MdlOffset;
    PVOID   BaseVa = NULL;
    PVOID   SlotVa = NULL;
    LONG    FreeIdx = -1;

    if (Mdl != NULL) {
      BaseVa = MmGetSystemAddressForMdlSafe(Mdl, NormalPagePriority | MdlMappingNoExecute);
      if (BaseVa != NULL) {
        SlotVa = (PUCHAR)BaseVa + ((SIZE_T)MdlOffPages << PAGE_SHIFT);
      }
    }

    ExAcquireFastMutex(&Disp->SlotLock);
    for (i = 0; i < ZUMA_DISP_SLOT_COUNT; i++) {
      if (Disp->Slots[i].Active && Disp->Slots[i].OffsetBytes == OffsetBytes &&
          Disp->Slots[i].hAllocation == A->MapApertureSegment.hAllocation) {
        FreeIdx = (LONG)i;
        break;
      }
      if (!Disp->Slots[i].Active && FreeIdx < 0) {
        FreeIdx = (LONG)i;
      }
    }
    if (FreeIdx >= 0) {
      Disp->Slots[FreeIdx].OffsetBytes = OffsetBytes;
      Disp->Slots[FreeIdx].SizeBytes = SizeBytes;
      Disp->Slots[FreeIdx].Mdl = Mdl;
      Disp->Slots[FreeIdx].MdlOffsetBytes = MdlOffPages << PAGE_SHIFT;
      Disp->Slots[FreeIdx].KernelVa = SlotVa;
      Disp->Slots[FreeIdx].Active = (SlotVa != NULL) ? TRUE : FALSE;
      Disp->Slots[FreeIdx].MapSeq = (ULONG)InterlockedIncrement(&Disp->MapCounter);
      Disp->Slots[FreeIdx].hAllocation = A->MapApertureSegment.hAllocation;
    }
    ExReleaseFastMutex(&Disp->SlotLock);

    {
      LONG N = InterlockedIncrement(&Disp->MapCount);
      if (N <= 16) {
        GpuLog('I', "zumadisp: map_aperture #%ld off=0x%llx size=0x%Ix mdl=%p va=%p slot=%ld alloc=%p",
               N, OffsetBytes, SizeBytes, Mdl, SlotVa, FreeIdx, A->MapApertureSegment.hAllocation);
      }
    }
  } else {
    ULONG64 OffsetBytes = (ULONG64)A->UnmapApertureSegment.OffsetInPages << PAGE_SHIFT;
    HANDLE hAlloc = A->UnmapApertureSegment.hAllocation;
    ExAcquireFastMutex(&Disp->SlotLock);
    for (i = 0; i < ZUMA_DISP_SLOT_COUNT; i++) {
      if (Disp->Slots[i].Active && Disp->Slots[i].OffsetBytes == OffsetBytes &&
          (hAlloc == NULL || Disp->Slots[i].hAllocation == hAlloc)) {
        RtlZeroMemory(&Disp->Slots[i], sizeof(Disp->Slots[i]));
      }
    }
    ExReleaseFastMutex(&Disp->SlotLock);
    InterlockedIncrement(&Disp->UnmapCount);
  }
}

VOID
ZumaDispNotifyPresent (_Inout_ struct _GPU_DEVICE *Dev)
{
  PZUMA_DISP Disp = (Dev != NULL) ? Dev->ZumaDisp : NULL;
  if (Disp != NULL && Disp->Enabled && !Disp->Stopping) {
    static volatile LONG NotifyCount = 0;
    LONG N = InterlockedIncrement(&NotifyCount);
    if (N <= 8) {
      GpuLog('I', "zumadisp: notify present #%ld pending=0x%llx", N,
             (ULONG64)InterlockedCompareExchange64(&Disp->PendingOffset, 0, 0));
    }
    KeSetEvent(&Disp->FlipEvent, IO_NO_INCREMENT, FALSE);
  }
}

/* ---- Child & Monitor DDIs ---- */

NTSTATUS
ZumaDispQueryChildRelations (_In_ CONST PVOID MiniportDeviceContext,
                             _Inout_updates_bytes_(ChildRelationsSize) PDXGK_CHILD_DESCRIPTOR ChildRelations,
                             _In_ ULONG ChildRelationsSize)
{
  ULONG Count;
  UNREFERENCED_PARAMETER(MiniportDeviceContext);

  if (ChildRelations == NULL || ChildRelationsSize < sizeof(DXGK_CHILD_DESCRIPTOR)) {
    return STATUS_INVALID_PARAMETER;
  }

  Count = ChildRelationsSize / (ULONG)sizeof(DXGK_CHILD_DESCRIPTOR);
  RtlZeroMemory(ChildRelations, ChildRelationsSize);

  ChildRelations[0].ChildDeviceType = TypeVideoOutput;
  ChildRelations[0].ChildCapabilities.Type.VideoOutput.InterfaceTechnology = D3DKMDT_VOT_INTERNAL;
  ChildRelations[0].ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness = D3DKMDT_MOA_NONE;
  ChildRelations[0].ChildCapabilities.Type.VideoOutput.SupportsSdtvModes = FALSE;
  ChildRelations[0].ChildCapabilities.HpdAwareness = HpdAwarenessAlwaysConnected;
  ChildRelations[0].AcpiUid = 0;
  ChildRelations[0].ChildUid = ZUMA_DISP_CHILD_UID;

  if (Count > 1) {
    ULONG i;
    for (i = 1; i < Count; i++) {
      ChildRelations[i].ChildDeviceType = TypeUninitialized;
    }
  }
  GpuLog('I', "zumadisp: QueryChildRelations size=%u count=%u uid=%u type=%u tech=%u hpd=%u",
         ChildRelationsSize, Count, ChildRelations[0].ChildUid,
         (ULONG)ChildRelations[0].ChildDeviceType,
         (ULONG)ChildRelations[0].ChildCapabilities.Type.VideoOutput.InterfaceTechnology,
         (ULONG)ChildRelations[0].ChildCapabilities.HpdAwareness);
  return STATUS_SUCCESS;
}

NTSTATUS
ZumaDispQueryChildStatus (_In_ CONST PVOID MiniportDeviceContext,
                          _Inout_ PDXGK_CHILD_STATUS ChildStatus,
                          _In_ BOOLEAN NonDestructiveOnly)
{
  UNREFERENCED_PARAMETER(MiniportDeviceContext);
  UNREFERENCED_PARAMETER(NonDestructiveOnly);

  if (ChildStatus == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  {
    static volatile LONG StatusCount = 0;
    LONG N = InterlockedIncrement(&StatusCount);
    if (N <= 8) {
      GpuLog('I', "zumadisp: QueryChildStatus #%ld uid=%u type=%u", N, ChildStatus->ChildUid,
             (ULONG)ChildStatus->Type);
    }
  }
  if (ChildStatus->ChildUid != ZUMA_DISP_CHILD_UID) {
    return STATUS_INVALID_PARAMETER;
  }
  if (ChildStatus->Type == StatusConnection) {
    ChildStatus->HotPlug.Connected = TRUE;
    return STATUS_SUCCESS;
  }
  if (ChildStatus->Type == StatusRotation) {
    ChildStatus->Rotation.Angle = 0;
    return STATUS_SUCCESS;
  }
  return STATUS_NOT_SUPPORTED;
}

static const UCHAR ZumaDispEdid[128] = {
  0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00, 0x69, 0xA1, 0x15, 0x07, 0x01, 0x00, 0x00, 0x00,
  0x01, 0x24, 0x01, 0x04, 0xA5, 0x07, 0x0F, 0x78, 0x1E, 0xEE, 0x95, 0xA3, 0x54, 0x4C, 0x99, 0x26,
  0x0F, 0x50, 0x54, 0x00, 0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
  0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x76, 0x48, 0x38, 0x78, 0x40, 0x60, 0xB0, 0x90, 0x30, 0x20,
  0x04, 0x00, 0x44, 0x97, 0x00, 0x00, 0x00, 0x1E, 0x00, 0x00, 0x00, 0xFC, 0x00, 0x5A, 0x75, 0x6D,
  0x61, 0x20, 0x44, 0x69, 0x73, 0x70, 0x6C, 0x61, 0x79, 0x0A, 0x00, 0x00, 0x00, 0xFD, 0x00, 0x30,
  0x3C, 0x78, 0xC8, 0x00, 0x0A, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x20, 0x00, 0x00, 0x00, 0x10,
  0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x45,
};

NTSTATUS
ZumaDispQueryDeviceDescriptor (_In_ CONST PVOID MiniportDeviceContext,
                               _In_ ULONG ChildUid,
                               _Inout_ PDXGK_DEVICE_DESCRIPTOR DeviceDescriptor)
{
  ULONG Copy;

  UNREFERENCED_PARAMETER(MiniportDeviceContext);
  if (ChildUid != ZUMA_DISP_CHILD_UID || DeviceDescriptor == NULL ||
      DeviceDescriptor->DescriptorBuffer == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  if (DeviceDescriptor->DescriptorOffset >= sizeof(ZumaDispEdid)) {
    return STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA;
  }
  Copy = (ULONG)sizeof(ZumaDispEdid) - DeviceDescriptor->DescriptorOffset;
  if (Copy > DeviceDescriptor->DescriptorLength) {
    Copy = DeviceDescriptor->DescriptorLength;
  }
  RtlCopyMemory(DeviceDescriptor->DescriptorBuffer,
                &ZumaDispEdid[DeviceDescriptor->DescriptorOffset], Copy);
  return STATUS_SUCCESS;
}

NTSTATUS
ZumaDispControlInterrupt (_In_ CONST HANDLE hAdapter,
                          _In_ CONST DXGK_INTERRUPT_TYPE InterruptType,
                          _In_ BOOLEAN EnableInterrupt)
{
  struct _GPU_DEVICE *Dev = (struct _GPU_DEVICE *)hAdapter;
  PZUMA_DISP          Disp = (Dev != NULL) ? Dev->ZumaDisp : NULL;

  if (Disp == NULL || !Disp->Enabled) {
    return STATUS_NOT_IMPLEMENTED;
  }
  if (InterruptType != DXGK_INTERRUPT_CRTC_VSYNC) {
    return STATUS_NOT_IMPLEMENTED;
  }

  if (EnableInterrupt) {
    InterlockedExchange(&Disp->VsyncEnabled, 1);
    if (Disp->HaveHwVsyncIrq && Disp->DeconVa != NULL) {
      /* Clear stale pending bits and enable DECON0 TE_RISE (extra) + FRAME_START */
      WRITE_REGISTER_ULONG((PULONG)(Disp->DeconVa + 0x0074u), (1u << 16));
      WRITE_REGISTER_ULONG((PULONG)(Disp->DeconVa + 0x0070u), (1u << 12) | (1u << 13));
      WRITE_REGISTER_ULONG((PULONG)(Disp->DeconVa + 0x0064u), (1u << 16));
      WRITE_REGISTER_ULONG((PULONG)(Disp->DeconVa + 0x0060u), (1u << 12) | (1u << 4) | 1u);
    } else if (Disp->VsyncTimer != NULL) {
      ExSetTimer(Disp->VsyncTimer, ZUMA_DISP_VSYNC_100NS, ZUMA_DISP_VSYNC_MS, NULL);
    }
  } else {
    InterlockedExchange(&Disp->VsyncEnabled, 0);
    if (Disp->HaveHwVsyncIrq && Disp->DeconVa != NULL) {
      WRITE_REGISTER_ULONG((PULONG)(Disp->DeconVa + 0x0060u), 0u);
      WRITE_REGISTER_ULONG((PULONG)(Disp->DeconVa + 0x0064u), 0u);
      WRITE_REGISTER_ULONG((PULONG)(Disp->DeconVa + 0x0074u), (1u << 16));
      WRITE_REGISTER_ULONG((PULONG)(Disp->DeconVa + 0x0070u), (1u << 12) | (1u << 13));
    }
    if (Disp->VsyncTimer != NULL) {
      ExCancelTimer(Disp->VsyncTimer, NULL);
    }
  }
  return STATUS_SUCCESS;
}

/* DIRQL hardware ISR for DECON0 GSIV 275 (frame_start) / 273 (extra/TE_RISE) */
BOOLEAN
ZumaDispIsr (_In_ struct _GPU_DEVICE *Dev)
{
  PZUMA_DISP Disp = (Dev != NULL) ? Dev->ZumaDisp : NULL;
  ULONG Pend, PendEx;
  BOOLEAN Claimed = FALSE;

  if (Disp == NULL || !Disp->Enabled || !Disp->HaveHwVsyncIrq || Disp->DeconVa == NULL) {
    return FALSE;
  }

  PendEx = READ_REGISTER_ULONG((PULONG)(Disp->DeconVa + 0x0074u));
  if ((PendEx & (1u << 16)) != 0u) {
    WRITE_REGISTER_ULONG((PULONG)(Disp->DeconVa + 0x0074u), (1u << 16));
    Claimed = TRUE;
  }
  Pend = READ_REGISTER_ULONG((PULONG)(Disp->DeconVa + 0x0070u));
  if ((Pend & ((1u << 12) | (1u << 13))) != 0u) {
    WRITE_REGISTER_ULONG((PULONG)(Disp->DeconVa + 0x0070u), Pend & ((1u << 12) | (1u << 13)));
    Claimed = TRUE;
  }
  if (!Claimed) {
    return FALSE;
  }

  if (InterlockedCompareExchange(&Disp->VsyncEnabled, 0, 0) != 0) {
    DXGKARGCB_NOTIFY_INTERRUPT_DATA Data;
    RtlZeroMemory(&Data, sizeof(Data));
    Data.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
    Data.CrtcVsync.VidPnTargetId = ZUMA_DISP_CHILD_UID;
    Data.CrtcVsync.PhysicalAddress.QuadPart = InterlockedCompareExchange64(&Disp->ActivePrimaryAddr, 0, 0);
    Dev->Iface.DxgkCbNotifyInterrupt(Dev->DxgkDeviceHandle, &Data);
    Dev->Iface.DxgkCbQueueDpc(Dev->DxgkDeviceHandle);
    InterlockedIncrement(&Disp->VsyncCount);
    InterlockedIncrement(&Disp->HwVsyncIrqCount);
  }
  return TRUE;
}

/* ---- VidPN DDIs ---- */

static NTSTATUS
ZumaDispIsSupportedVidPn (_In_ CONST HANDLE hAdapter, INOUT_PDXGKARG_ISSUPPORTEDVIDPN pIsSupportedVidPn)
{
  const DXGK_VIDPN_INTERFACE         *VidPnIf = NULL;
  D3DKMDT_HVIDPNTOPOLOGY              Topo = NULL;
  const DXGK_VIDPNTOPOLOGY_INTERFACE *TopoIf = NULL;
  SIZE_T                              NumPaths = 0;
  NTSTATUS                            St;

  if (hAdapter == NULL || pIsSupportedVidPn == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  pIsSupportedVidPn->IsVidPnSupported = FALSE;

  if (pIsSupportedVidPn->hDesiredVidPn == NULL) {
    return STATUS_SUCCESS;
  }
  St = ((struct _GPU_DEVICE *)hAdapter)->Iface.DxgkCbQueryVidPnInterface(
      pIsSupportedVidPn->hDesiredVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &VidPnIf);
  if (!NT_SUCCESS(St)) {
    return St;
  }
  St = VidPnIf->pfnGetTopology(pIsSupportedVidPn->hDesiredVidPn, &Topo, &TopoIf);
  if (!NT_SUCCESS(St) || Topo == NULL || TopoIf == NULL) {
    return St;
  }
  St = TopoIf->pfnGetNumPathsFromSource(Topo, ZUMA_DISP_SOURCE_ID, &NumPaths);
  if (St == STATUS_GRAPHICS_SOURCE_NOT_IN_TOPOLOGY) {
    pIsSupportedVidPn->IsVidPnSupported = TRUE;
    return STATUS_SUCCESS;
  }
  if (NT_SUCCESS(St) && NumPaths <= 1) {
    pIsSupportedVidPn->IsVidPnSupported = TRUE;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
ZumaDispAddSourceMode (_In_ PZUMA_DISP Disp,
                       _In_ const DXGK_VIDPNSOURCEMODESET_INTERFACE *SrcIf,
                       _In_ D3DKMDT_HVIDPNSOURCEMODESET SrcSet,
                       _In_ BOOLEAN Pin)
{
  D3DKMDT_VIDPN_SOURCE_MODE *Mode = NULL;
  NTSTATUS                   St;

  St = SrcIf->pfnCreateNewModeInfo(SrcSet, &Mode);
  if (!NT_SUCCESS(St)) {
    return St;
  }
  Mode->Type = D3DKMDT_RMT_GRAPHICS;
  Mode->Format.Graphics.PrimSurfSize.cx = (LONG)Disp->Width;
  Mode->Format.Graphics.PrimSurfSize.cy = (LONG)Disp->Height;
  Mode->Format.Graphics.VisibleRegionSize.cx = (LONG)Disp->Width;
  Mode->Format.Graphics.VisibleRegionSize.cy = (LONG)Disp->Height;
  Mode->Format.Graphics.Stride = Disp->Width * 4u;
  Mode->Format.Graphics.PixelFormat = D3DDDIFMT_A8R8G8B8;
  Mode->Format.Graphics.ColorBasis = D3DKMDT_CB_SRGB;
  Mode->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;

  St = SrcIf->pfnAddMode(SrcSet, Mode);
  if (!NT_SUCCESS(St)) {
    SrcIf->pfnReleaseModeInfo(SrcSet, Mode);
    return St;
  }
  if (Pin) {
    St = SrcIf->pfnPinMode(SrcSet, Mode->Id);
  }
  return St;
}

static NTSTATUS
ZumaDispAddTargetMode (_In_ PZUMA_DISP Disp,
                       _In_ const DXGK_VIDPNTARGETMODESET_INTERFACE *TgtIf,
                       _In_ D3DKMDT_HVIDPNTARGETMODESET TgtSet,
                       _In_ BOOLEAN Pin)
{
  D3DKMDT_VIDPN_TARGET_MODE *Mode = NULL;
  NTSTATUS                   St;

  St = TgtIf->pfnCreateNewModeInfo(TgtSet, &Mode);
  if (!NT_SUCCESS(St)) {
    return St;
  }
  ZumaDispFillVideoSignal(Disp, &Mode->VideoSignalInfo);
  Mode->Preference = D3DKMDT_MP_PREFERRED;

  St = TgtIf->pfnAddMode(TgtSet, Mode);
  if (!NT_SUCCESS(St)) {
    TgtIf->pfnReleaseModeInfo(TgtSet, Mode);
    return St;
  }
  if (Pin) {
    St = TgtIf->pfnPinMode(TgtSet, Mode->Id);
  }
  return St;
}

static NTSTATUS
ZumaDispRecommendFunctionalVidPn (_In_ CONST HANDLE hAdapter,
                                  _In_ CONST DXGKARG_RECOMMENDFUNCTIONALVIDPN *CONST pArgs)
{
  struct _GPU_DEVICE                     *Dev = (struct _GPU_DEVICE *)hAdapter;
  PZUMA_DISP                              Disp = (Dev != NULL) ? Dev->ZumaDisp : NULL;
  const DXGK_VIDPN_INTERFACE             *VidPnIf = NULL;
  D3DKMDT_HVIDPNTOPOLOGY                  Topo = NULL;
  const DXGK_VIDPNTOPOLOGY_INTERFACE     *TopoIf = NULL;
  D3DKMDT_VIDPN_PRESENT_PATH             *Path = NULL;
  D3DKMDT_HVIDPNSOURCEMODESET             SrcSet = NULL;
  const DXGK_VIDPNSOURCEMODESET_INTERFACE *SrcIf = NULL;
  D3DKMDT_HVIDPNTARGETMODESET             TgtSet = NULL;
  const DXGK_VIDPNTARGETMODESET_INTERFACE *TgtIf = NULL;
  NTSTATUS                                St;

  if (Disp == NULL || pArgs == NULL || pArgs->hRecommendedFunctionalVidPn == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  St = Dev->Iface.DxgkCbQueryVidPnInterface(pArgs->hRecommendedFunctionalVidPn,
                                             DXGK_VIDPN_INTERFACE_VERSION_V1, &VidPnIf);
  if (!NT_SUCCESS(St)) {
    return St;
  }
  St = VidPnIf->pfnGetTopology(pArgs->hRecommendedFunctionalVidPn, &Topo, &TopoIf);
  if (!NT_SUCCESS(St)) {
    return St;
  }

  St = TopoIf->pfnCreateNewPathInfo(Topo, &Path);
  if (!NT_SUCCESS(St)) {
    return St;
  }
  Path->VidPnSourceId = ZUMA_DISP_SOURCE_ID;
  Path->VidPnTargetId = ZUMA_DISP_CHILD_UID;
  Path->ImportanceOrdinal = D3DKMDT_VPPI_PRIMARY;
  Path->ContentTransformation.Scaling = D3DKMDT_VPPS_IDENTITY;
  Path->ContentTransformation.ScalingSupport.Identity = 1;
  Path->ContentTransformation.Rotation = D3DKMDT_VPPR_IDENTITY;
  Path->ContentTransformation.RotationSupport.Identity = 1;
  Path->ContentTransformation.RotationSupport.Offset0 = 1;
  Path->VisibleFromActiveTLOffset.cx = 0;
  Path->VisibleFromActiveTLOffset.cy = 0;
  Path->VisibleFromActiveBROffset.cx = 0;
  Path->VisibleFromActiveBROffset.cy = 0;
  Path->GammaRamp.Type = D3DDDI_GAMMARAMP_DEFAULT;
  Path->Content = D3DKMDT_VPPC_GRAPHICS;
  Path->CopyProtection.CopyProtectionType = D3DKMDT_VPPMT_NOPROTECTION;

  St = TopoIf->pfnAddPath(Topo, Path);
  if (!NT_SUCCESS(St)) {
    TopoIf->pfnReleasePathInfo(Topo, Path);
    return St;
  }

  /* Source mode set */
  St = VidPnIf->pfnCreateNewSourceModeSet(pArgs->hRecommendedFunctionalVidPn, ZUMA_DISP_SOURCE_ID, &SrcSet, &SrcIf);
  if (!NT_SUCCESS(St)) {
    return St;
  }
  St = ZumaDispAddSourceMode(Disp, SrcIf, SrcSet, TRUE);
  if (!NT_SUCCESS(St)) {
    VidPnIf->pfnReleaseSourceModeSet(pArgs->hRecommendedFunctionalVidPn, SrcSet);
    return St;
  }
  St = VidPnIf->pfnAssignSourceModeSet(pArgs->hRecommendedFunctionalVidPn, ZUMA_DISP_SOURCE_ID, SrcSet);
  if (!NT_SUCCESS(St)) {
    VidPnIf->pfnReleaseSourceModeSet(pArgs->hRecommendedFunctionalVidPn, SrcSet);
    return St;
  }

  /* Target mode set */
  St = VidPnIf->pfnCreateNewTargetModeSet(pArgs->hRecommendedFunctionalVidPn, ZUMA_DISP_CHILD_UID, &TgtSet, &TgtIf);
  if (!NT_SUCCESS(St)) {
    return St;
  }
  St = ZumaDispAddTargetMode(Disp, TgtIf, TgtSet, TRUE);
  if (!NT_SUCCESS(St)) {
    VidPnIf->pfnReleaseTargetModeSet(pArgs->hRecommendedFunctionalVidPn, TgtSet);
    return St;
  }
  St = VidPnIf->pfnAssignTargetModeSet(pArgs->hRecommendedFunctionalVidPn, ZUMA_DISP_CHILD_UID, TgtSet);
  if (!NT_SUCCESS(St)) {
    VidPnIf->pfnReleaseTargetModeSet(pArgs->hRecommendedFunctionalVidPn, TgtSet);
    return St;
  }

  return STATUS_SUCCESS;
}

static NTSTATUS
ZumaDispEnumVidPnCofuncModality (_In_ CONST HANDLE hAdapter,
                                 _In_ CONST DXGKARG_ENUMVIDPNCOFUNCMODALITY *CONST pArgs)
{
  struct _GPU_DEVICE                     *Dev = (struct _GPU_DEVICE *)hAdapter;
  PZUMA_DISP                              Disp = (Dev != NULL) ? Dev->ZumaDisp : NULL;
  const DXGK_VIDPN_INTERFACE             *VidPnIf = NULL;
  D3DKMDT_HVIDPNTOPOLOGY                  Topo = NULL;
  const DXGK_VIDPNTOPOLOGY_INTERFACE     *TopoIf = NULL;
  CONST D3DKMDT_VIDPN_PRESENT_PATH       *Path = NULL;
  CONST D3DKMDT_VIDPN_PRESENT_PATH       *NextPath = NULL;
  NTSTATUS                                St;

  if (Disp == NULL || pArgs == NULL || pArgs->hConstrainingVidPn == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  St = Dev->Iface.DxgkCbQueryVidPnInterface(pArgs->hConstrainingVidPn,
                                             DXGK_VIDPN_INTERFACE_VERSION_V1, &VidPnIf);
  if (!NT_SUCCESS(St)) {
    return St;
  }
  St = VidPnIf->pfnGetTopology(pArgs->hConstrainingVidPn, &Topo, &TopoIf);
  if (!NT_SUCCESS(St)) {
    return St;
  }

  St = TopoIf->pfnAcquireFirstPathInfo(Topo, &Path);
  while (NT_SUCCESS(St) && Path != NULL) {
    BOOLEAN UpdatePath = FALSE;
    D3DKMDT_VIDPN_PRESENT_PATH ModPath = *Path;

    if (pArgs->EnumPivotType != D3DKMDT_EPT_VIDPNSOURCE ||
        pArgs->EnumPivot.VidPnSourceId != Path->VidPnSourceId) {
      D3DKMDT_HVIDPNSOURCEMODESET SrcSet = NULL;
      const DXGK_VIDPNSOURCEMODESET_INTERFACE *SrcIf = NULL;
      if (NT_SUCCESS(VidPnIf->pfnAcquireSourceModeSet(pArgs->hConstrainingVidPn, Path->VidPnSourceId, &SrcSet, &SrcIf))) {
        CONST D3DKMDT_VIDPN_SOURCE_MODE *Pinned = NULL;
        if (!NT_SUCCESS(SrcIf->pfnAcquirePinnedModeInfo(SrcSet, &Pinned)) || Pinned == NULL) {
          D3DKMDT_HVIDPNSOURCEMODESET NewSet = NULL;
          const DXGK_VIDPNSOURCEMODESET_INTERFACE *NewIf = NULL;
          VidPnIf->pfnReleaseSourceModeSet(pArgs->hConstrainingVidPn, SrcSet);
          if (NT_SUCCESS(VidPnIf->pfnCreateNewSourceModeSet(pArgs->hConstrainingVidPn, Path->VidPnSourceId, &NewSet, &NewIf))) {
            if (NT_SUCCESS(ZumaDispAddSourceMode(Disp, NewIf, NewSet, FALSE))) {
              VidPnIf->pfnAssignSourceModeSet(pArgs->hConstrainingVidPn, Path->VidPnSourceId, NewSet);
            } else {
              VidPnIf->pfnReleaseSourceModeSet(pArgs->hConstrainingVidPn, NewSet);
            }
          }
        } else {
          SrcIf->pfnReleaseModeInfo(SrcSet, Pinned);
          VidPnIf->pfnReleaseSourceModeSet(pArgs->hConstrainingVidPn, SrcSet);
        }
      }
    }

    if (pArgs->EnumPivotType != D3DKMDT_EPT_VIDPNTARGET ||
        pArgs->EnumPivot.VidPnTargetId != Path->VidPnTargetId) {
      D3DKMDT_HVIDPNTARGETMODESET TgtSet = NULL;
      const DXGK_VIDPNTARGETMODESET_INTERFACE *TgtIf = NULL;
      if (NT_SUCCESS(VidPnIf->pfnAcquireTargetModeSet(pArgs->hConstrainingVidPn, Path->VidPnTargetId, &TgtSet, &TgtIf))) {
        CONST D3DKMDT_VIDPN_TARGET_MODE *Pinned = NULL;
        if (!NT_SUCCESS(TgtIf->pfnAcquirePinnedModeInfo(TgtSet, &Pinned)) || Pinned == NULL) {
          D3DKMDT_HVIDPNTARGETMODESET NewSet = NULL;
          const DXGK_VIDPNTARGETMODESET_INTERFACE *NewIf = NULL;
          VidPnIf->pfnReleaseTargetModeSet(pArgs->hConstrainingVidPn, TgtSet);
          if (NT_SUCCESS(VidPnIf->pfnCreateNewTargetModeSet(pArgs->hConstrainingVidPn, Path->VidPnTargetId, &NewSet, &NewIf))) {
            if (NT_SUCCESS(ZumaDispAddTargetMode(Disp, NewIf, NewSet, FALSE))) {
              VidPnIf->pfnAssignTargetModeSet(pArgs->hConstrainingVidPn, Path->VidPnTargetId, NewSet);
            } else {
              VidPnIf->pfnReleaseTargetModeSet(pArgs->hConstrainingVidPn, NewSet);
            }
          }
        } else {
          TgtIf->pfnReleaseModeInfo(TgtSet, Pinned);
          VidPnIf->pfnReleaseTargetModeSet(pArgs->hConstrainingVidPn, TgtSet);
        }
      }
    }

    if (pArgs->EnumPivotType != D3DKMDT_EPT_SCALING &&
        Path->ContentTransformation.Scaling == D3DKMDT_VPPS_UNPINNED) {
      RtlZeroMemory(&ModPath.ContentTransformation.ScalingSupport, sizeof(ModPath.ContentTransformation.ScalingSupport));
      ModPath.ContentTransformation.ScalingSupport.Identity = 1;
      UpdatePath = TRUE;
    }
    if (pArgs->EnumPivotType != D3DKMDT_EPT_ROTATION &&
        Path->ContentTransformation.Rotation == D3DKMDT_VPPR_UNPINNED) {
      RtlZeroMemory(&ModPath.ContentTransformation.RotationSupport, sizeof(ModPath.ContentTransformation.RotationSupport));
      ModPath.ContentTransformation.RotationSupport.Identity = 1;
      ModPath.ContentTransformation.RotationSupport.Offset0 = 1;
      UpdatePath = TRUE;
    }
    if (UpdatePath) {
      (VOID)TopoIf->pfnUpdatePathSupportInfo(Topo, &ModPath);
    }

    NextPath = NULL;
    St = TopoIf->pfnAcquireNextPathInfo(Topo, Path, &NextPath);
    TopoIf->pfnReleasePathInfo(Topo, Path);
    Path = (St == STATUS_SUCCESS) ? NextPath : NULL;
  }

  return STATUS_SUCCESS;
}

static NTSTATUS
ZumaDispRecommendMonitorModes (_In_ CONST HANDLE hAdapter,
                               _In_ CONST DXGKARG_RECOMMENDMONITORMODES *CONST pArgs)
{
  struct _GPU_DEVICE                  *Dev = (struct _GPU_DEVICE *)hAdapter;
  PZUMA_DISP                           Disp = (Dev != NULL) ? Dev->ZumaDisp : NULL;
  D3DKMDT_MONITOR_SOURCE_MODE         *Mode = NULL;
  NTSTATUS                             St;

  if (Disp == NULL || pArgs == NULL || pArgs->pMonitorSourceModeSetInterface == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  St = pArgs->pMonitorSourceModeSetInterface->pfnCreateNewModeInfo(pArgs->hMonitorSourceModeSet, &Mode);
  if (!NT_SUCCESS(St)) {
    return St;
  }
  ZumaDispFillVideoSignal(Disp, &Mode->VideoSignalInfo);
  Mode->Origin = D3DKMDT_MCO_DRIVER;
  Mode->Preference = D3DKMDT_MP_PREFERRED;
  Mode->ColorBasis = D3DKMDT_CB_SRGB;
  Mode->ColorCoeffDynamicRanges.FirstChannel = 8;
  Mode->ColorCoeffDynamicRanges.SecondChannel = 8;
  Mode->ColorCoeffDynamicRanges.ThirdChannel = 8;
  Mode->ColorCoeffDynamicRanges.FourthChannel = 8;

  St = pArgs->pMonitorSourceModeSetInterface->pfnAddMode(pArgs->hMonitorSourceModeSet, Mode);
  if (!NT_SUCCESS(St)) {
    pArgs->pMonitorSourceModeSetInterface->pfnReleaseModeInfo(pArgs->hMonitorSourceModeSet, Mode);
  }
  return St;
}

static NTSTATUS
ZumaDispCommitVidPn (_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_COMMITVIDPN *CONST pArgs)
{
  struct _GPU_DEVICE *Dev = (struct _GPU_DEVICE *)hAdapter;
  PZUMA_DISP          Disp = (Dev != NULL) ? Dev->ZumaDisp : NULL;
  UNREFERENCED_PARAMETER(pArgs);

  if (Disp == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  Disp->Visible = TRUE;
  GpuLog('I', "zumadisp: CommitVidPn accepted (%ux%u@%uHz)", Disp->Width, Disp->Height, ZUMA_DISP_REFRESH_HZ);
  return STATUS_SUCCESS;
}

static NTSTATUS
ZumaDispSetVidPnSourceVisibility (_In_ CONST HANDLE hAdapter,
                                  _In_ CONST DXGKARG_SETVIDPNSOURCEVISIBILITY *pArgs)
{
  struct _GPU_DEVICE *Dev = (struct _GPU_DEVICE *)hAdapter;
  PZUMA_DISP          Disp = (Dev != NULL) ? Dev->ZumaDisp : NULL;

  if (Disp != NULL && pArgs != NULL) {
    static volatile LONG VisCount = 0;
    LONG N = InterlockedIncrement(&VisCount);
    if (N <= 8 || pArgs->Visible) {
      GpuLog('I', "zumadisp: visibility #%ld visible=%u source=%u", N, (ULONG)pArgs->Visible,
             (ULONG)pArgs->VidPnSourceId);
    }
    Disp->Visible = pArgs->Visible ? TRUE : FALSE;
    if (Disp->Visible) {
      KeSetEvent(&Disp->FlipEvent, IO_NO_INCREMENT, FALSE);
    }
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
ZumaDispUpdateActiveVidPnPresentPath (_In_ CONST HANDLE hAdapter,
                                      _In_ CONST DXGKARG_UPDATEACTIVEVIDPNPRESENTPATH *CONST pArgs)
{
  UNREFERENCED_PARAMETER(hAdapter);
  UNREFERENCED_PARAMETER(pArgs);
  return STATUS_SUCCESS;
}

static NTSTATUS
ZumaDispQueryVidPnHWCapability (_In_ CONST HANDLE hAdapter,
                                _Inout_ DXGKARG_QUERYVIDPNHWCAPABILITY *pArgs)
{
  UNREFERENCED_PARAMETER(hAdapter);
  if (pArgs != NULL) {
    pArgs->VidPnHWCaps.DriverRotation = 0;
    pArgs->VidPnHWCaps.DriverScaling = 0;
    pArgs->VidPnHWCaps.DriverCloning = 0;
    pArgs->VidPnHWCaps.DriverColorConvert = 0;
    pArgs->VidPnHWCaps.DriverLinkedAdapaterOutput = 0;
    pArgs->VidPnHWCaps.DriverRemoteDisplay = 0;
  }
  return STATUS_SUCCESS;
}

/* ---- Flip & ScanLine DDIs (DIRQL-safe!) ---- */

static NTSTATUS
ZumaDispQueueFlip (_In_ PZUMA_DISP Disp, _In_ LONGLONG Addr)
{
  if (Disp == NULL || !Disp->Enabled) {
    return STATUS_SUCCESS;
  }
  InterlockedExchange64(&Disp->PendingOffset, Addr);
  InterlockedExchange64(&Disp->ActivePrimaryAddr, Addr);
  InterlockedIncrement(&Disp->PendingSeq);
  {
    LONG Fn = InterlockedIncrement(&Disp->FlipCount);
    if (Fn <= 8 || (Fn % 600) == 0) {
      GpuLog('I', "zumadisp: flip #%ld addr=0x%llx", Fn, (ULONG64)Addr);
    }
  }
  KeInsertQueueDpc(&Disp->FlipDpc, NULL, NULL);
  return STATUS_SUCCESS;
}

static NTSTATUS
ZumaDispSetVidPnSourceAddress (_In_ CONST HANDLE hAdapter,
                               _In_ CONST DXGKARG_SETVIDPNSOURCEADDRESS *pArgs)
{
  struct _GPU_DEVICE *Dev = (struct _GPU_DEVICE *)hAdapter;
  if (Dev == NULL || Dev->ZumaDisp == NULL || pArgs == NULL) {
    return STATUS_SUCCESS;
  }
  {
    static volatile LONG AddrLog = 0;
    LONG N = InterlockedIncrement(&AddrLog);
    if (N <= 8) {
      GpuLog('I', "zumadisp: SetVidPnSourceAddress #%ld src=%u addr=0x%llx seg=%u",
             N, (ULONG)pArgs->VidPnSourceId, (ULONG64)pArgs->PrimaryAddress.QuadPart,
             (ULONG)pArgs->PrimarySegment);
    }
  }
  return ZumaDispQueueFlip(Dev->ZumaDisp, pArgs->PrimaryAddress.QuadPart);
}

static NTSTATUS
ZumaDispSetVidPnSourceAddressWithMpo (_In_ CONST HANDLE hAdapter,
                                      _In_ CONST DXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY *pArgs)
{
  struct _GPU_DEVICE *Dev = (struct _GPU_DEVICE *)hAdapter;
  if (Dev == NULL || Dev->ZumaDisp == NULL || pArgs == NULL) {
    return STATUS_SUCCESS;
  }
  {
    static volatile LONG MpoLog = 0;
    LONG N = InterlockedIncrement(&MpoLog);
    if (N <= 8) {
      GpuLog('I', "zumadisp: SetVidPnSourceAddressWithMpo #%ld src=%u planes=%u enabled=%u",
             N, (ULONG)pArgs->VidPnSourceId, pArgs->PlaneCount,
             (ULONG)((pArgs->PlaneCount > 0 && pArgs->pPlanes != NULL) ? pArgs->pPlanes[0].Enabled : 0));
    }
  }
  if (pArgs->PlaneCount > 0 && pArgs->pPlanes != NULL && pArgs->pPlanes[0].Enabled) {
    return ZumaDispQueueFlip(Dev->ZumaDisp, pArgs->pPlanes[0].AllocationAddress.QuadPart);
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
ZumaDispSetVidPnSourceAddressWithMpo3 (_In_ CONST HANDLE hAdapter,
                                       IN_OUT_PDXGKARG_SETVIDPNSOURCEADDRESSWITHMULTIPLANEOVERLAY3 pArgs)
{
  struct _GPU_DEVICE *Dev = (struct _GPU_DEVICE *)hAdapter;
  if (Dev == NULL || Dev->ZumaDisp == NULL || pArgs == NULL) {
    return STATUS_SUCCESS;
  }
  {
    static volatile LONG Mpo3Log = 0;
    LONG N = InterlockedIncrement(&Mpo3Log);
    if (N <= 8) {
      GpuLog('I', "zumadisp: SetVidPnSourceAddressWithMpo3 #%ld src=%u planes=%u p0=%p enabled=%u ctx=%u",
             N, (ULONG)pArgs->VidPnSourceId, pArgs->PlaneCount,
             (PVOID)((pArgs->PlaneCount > 0 && pArgs->ppPlanes != NULL) ? pArgs->ppPlanes[0] : NULL),
             (ULONG)((pArgs->PlaneCount > 0 && pArgs->ppPlanes != NULL && pArgs->ppPlanes[0] != NULL) ? pArgs->ppPlanes[0]->InputFlags.Enabled : 0),
             (ULONG)((pArgs->PlaneCount > 0 && pArgs->ppPlanes != NULL && pArgs->ppPlanes[0] != NULL) ? pArgs->ppPlanes[0]->ContextCount : 0));
    }
  }
  if (pArgs->PlaneCount > 0 && pArgs->ppPlanes != NULL && pArgs->ppPlanes[0] != NULL &&
      pArgs->ppPlanes[0]->InputFlags.Enabled &&
      pArgs->ppPlanes[0]->ContextCount > 0 &&
      pArgs->ppPlanes[0]->ppContextData != NULL &&
      pArgs->ppPlanes[0]->ppContextData[0] != NULL) {
    PZUMA_DISP Disp = Dev->ZumaDisp;
    HANDLE hAlloc = pArgs->ppPlanes[0]->ppContextData[0]->hAllocation;
    UINT SegId = pArgs->ppPlanes[0]->ppContextData[0]->SegmentId;
    LONGLONG SegOff = pArgs->ppPlanes[0]->ppContextData[0]->SegmentAddress.QuadPart;
    InterlockedExchange64(&Disp->ActiveAlloc, (LONG64)(ULONG_PTR)hAlloc);
    if (SegId == 2u && Disp->ScanPoolVa != NULL && Disp->DeconVa != NULL && Disp->DppL0Va != NULL &&
        Disp->ScanPoolPhys.HighPart == 0 && SegOff >= 0 && (SIZE_T)SegOff < Disp->ScanPoolSize) {
      ULONG Phys32 = Disp->ScanPoolPhys.LowPart + (ULONG)SegOff;
      LONG Zc = InterlockedIncrement(&Disp->ZeroCopyFlips);
      WRITE_REGISTER_ULONG((PULONG)(Disp->DppL0Va + 0x0010), 1088u); /* 4352 / 4 pixels */
      WRITE_REGISTER_ULONG((PULONG)(Disp->DppL0Va + 0x0050), 0u);
      WRITE_REGISTER_ULONG((PULONG)(Disp->DppL0Va + 0x0040), Phys32);
      WRITE_REGISTER_ULONG((PULONG)(Disp->DeconVa + 0x0050), (1u << 31) | (1u << 5));
      InterlockedExchange64(&Disp->ActivePrimaryAddr, SegOff);
      InterlockedIncrement(&Disp->FlipCount);
      if (Zc <= 12 || (Zc % 600) == 0) {
        GpuLog('I', "decon0.zerocopy #%ld seg=2 off=0x%llx pa=0x%08x stride=4352",
               Zc, (ULONG64)SegOff, Phys32);
      }
      return STATUS_SUCCESS;
    }
    return ZumaDispQueueFlip(Disp, SegOff);
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
ZumaDispGetScanLine (_In_ CONST HANDLE hAdapter, INOUT_PDXGKARG_GETSCANLINE pArgs)
{
  struct _GPU_DEVICE *Dev = (struct _GPU_DEVICE *)hAdapter;
  PZUMA_DISP          Disp = (Dev != NULL) ? Dev->ZumaDisp : NULL;

  if (Disp == NULL || pArgs == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  if (Disp->QpcFreq.QuadPart > 0) {
    LARGE_INTEGER Now = KeQueryPerformanceCounter(NULL);
    LONGLONG      Elapsed = Now.QuadPart - Disp->StartQpc.QuadPart;
    LONGLONG      VTotal = (LONGLONG)Disp->Height + 20;
    LONGLONG      FrameTicks = Disp->QpcFreq.QuadPart / ZUMA_DISP_REFRESH_HZ;
    if (FrameTicks > 0 && Elapsed >= 0) {
      LONGLONG InFrame = Elapsed % FrameTicks;
      UINT     Line = (UINT)((InFrame * VTotal) / FrameTicks);
      pArgs->InVerticalBlank = (Line >= Disp->Height) ? TRUE : FALSE;
      pArgs->ScanLine = (Line < Disp->Height) ? Line : 0;
      return STATUS_SUCCESS;
    }
  }
  pArgs->InVerticalBlank = FALSE;
  pArgs->ScanLine = 0;
  return STATUS_SUCCESS;
}

/* ---- Cursor, MPO, Misc Display DDIs ---- */

static NTSTATUS
ZumaDispSetPointerPosition (_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_SETPOINTERPOSITION *pArgs)
{
  UNREFERENCED_PARAMETER(hAdapter);
  UNREFERENCED_PARAMETER(pArgs);
  return STATUS_NOT_SUPPORTED;
}

static NTSTATUS
ZumaDispSetPointerShape (_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_SETPOINTERSHAPE *pArgs)
{
  UNREFERENCED_PARAMETER(hAdapter);
  UNREFERENCED_PARAMETER(pArgs);
  return STATUS_NOT_SUPPORTED;
}

static NTSTATUS
ZumaDispGetMultiPlaneOverlayCaps (_In_ CONST HANDLE hAdapter,
                                  _Inout_ DXGKARG_GETMULTIPLANEOVERLAYCAPS *pArgs)
{
  UNREFERENCED_PARAMETER(hAdapter);
  if (pArgs != NULL) {
    RtlZeroMemory(&pArgs->OverlayCaps, sizeof(pArgs->OverlayCaps));
    pArgs->MaxPlanes = 1;
    pArgs->MaxRGBPlanes = 1;
    pArgs->MaxYUVPlanes = 0;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
ZumaDispCheckMultiPlaneOverlaySupport3 (_In_ CONST HANDLE hAdapter,
                                        _Inout_ DXGKARG_CHECKMULTIPLANEOVERLAYSUPPORT3 *pArgs)
{
  UNREFERENCED_PARAMETER(hAdapter);
  if (pArgs == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  pArgs->Supported = (pArgs->PlaneCount <= 1) ? TRUE : FALSE;
  pArgs->ReturnInfo.Value = 0;
  return STATUS_SUCCESS;
}

static NTSTATUS
ZumaDispUpdateMonitorLinkInfo (_In_ CONST HANDLE hAdapter, _Inout_ DXGKARG_UPDATEMONITORLINKINFO *pArgs)
{
  UNREFERENCED_PARAMETER(hAdapter);
  UNREFERENCED_PARAMETER(pArgs);
  return STATUS_SUCCESS;
}

static NTSTATUS
ZumaDispControlModeBehavior (_In_ CONST HANDLE hAdapter, _Inout_ DXGKARG_CONTROLMODEBEHAVIOR *pArgs)
{
  UNREFERENCED_PARAMETER(hAdapter);
  if (pArgs != NULL) {
    pArgs->NotSatisfied.Value = 0;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
ZumaDispSetTargetContentType (_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_SETTARGETCONTENTTYPE *pArgs)
{
  UNREFERENCED_PARAMETER(hAdapter);
  UNREFERENCED_PARAMETER(pArgs);
  return STATUS_SUCCESS;
}

static NTSTATUS
ZumaDispSetTargetGamma (_In_ CONST HANDLE hAdapter, _In_ CONST DXGKARG_SETTARGETGAMMA *pArgs)
{
  UNREFERENCED_PARAMETER(hAdapter);
  UNREFERENCED_PARAMETER(pArgs);
  return STATUS_SUCCESS;
}

static NTSTATUS
ZumaDispGetChildContainerId (_In_ CONST PVOID MiniportDeviceContext,
                             _In_ ULONG ChildUid,
                             _Inout_ PDXGK_CHILD_CONTAINER_ID ContainerId)
{
  UNREFERENCED_PARAMETER(MiniportDeviceContext);
  UNREFERENCED_PARAMETER(ChildUid);
  UNREFERENCED_PARAMETER(ContainerId);
  return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS
ZumaDispSetTimingsFromVidPn (_In_ CONST HANDLE hAdapter, IN_OUT_PDXGKARG_SETTIMINGSFROMVIDPN pArgs)
{
  struct _GPU_DEVICE *Dev = (struct _GPU_DEVICE *)hAdapter;
  PZUMA_DISP          Disp = (Dev != NULL) ? Dev->ZumaDisp : NULL;
  UINT                i;

  if (Disp == NULL || pArgs == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  if (pArgs->pResultsFlags != NULL) {
    RtlZeroMemory(pArgs->pResultsFlags, sizeof(*pArgs->pResultsFlags));
  }
  for (i = 0; i < pArgs->PathCount && pArgs->pSetTimingPathInfo != NULL; i++) {
    DXGK_SET_TIMING_PATH_INFO *P = &pArgs->pSetTimingPathInfo[i];

    P->OutputFlags = 0;
    P->DiagnosticInfo = 0;
    RtlZeroMemory(&P->TargetState, sizeof(P->TargetState));
    P->TargetState.ConnectionChangeId = 1; /* nonzero link-state change id */
    P->TargetState.TargetId = P->VidPnTargetId;
    P->TargetState.ConnectionStatus = (DXGK_CONNECTION_STATUS)14; /* LinkConfigurationSucceeded */
    P->TargetState.Reserved = 0;
    P->TargetState.MonitorConnect.LinkTargetType = D3DKMDT_VOT_INTERNAL;
  }
  Disp->Visible = TRUE;
  GpuLog('I', "zumadisp: SetTimingsFromVidPn accepted (%u path(s), %ux%u@%uHz)",
         pArgs->PathCount, Disp->Width, Disp->Height, ZUMA_DISP_REFRESH_HZ);
  return STATUS_SUCCESS;
}

static NTSTATUS
ZumaDispQueryConnectionChange (_In_ CONST HANDLE hAdapter, IN_PDXGKARG_QUERYCONNECTIONCHANGE pArgs)
{
  struct _GPU_DEVICE *Dev = (struct _GPU_DEVICE *)hAdapter;
  PZUMA_DISP          Disp = (Dev != NULL) ? Dev->ZumaDisp : NULL;

  if (Disp == NULL || pArgs == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  if (InterlockedExchange(&Disp->CchgPending, 0) == 0) {
    return STATUS_ALREADY_COMPLETE;
  }
  RtlZeroMemory(&pArgs->ConnectionChange, sizeof(pArgs->ConnectionChange));
  pArgs->ConnectionChange.ConnectionChangeId = (ULONGLONG)InterlockedIncrement(&Disp->CchgNextId);
  pArgs->ConnectionChange.TargetId = ZUMA_DISP_CHILD_UID;
  pArgs->ConnectionChange.ConnectionStatus =
      (DXGK_CONNECTION_STATUS)InterlockedCompareExchange(&Disp->CchgPendingStatus, 0, 0);
  pArgs->ConnectionChange.Reserved = 0;
  pArgs->ConnectionChange.MonitorConnect.LinkTargetType = D3DKMDT_VOT_INTERNAL;
#if (DXGKDDI_INTERFACE_VERSION >= DXGKDDI_INTERFACE_VERSION_WDDM3_0)
  RtlZeroMemory(&pArgs->Usb4MonitorInfo, sizeof(pArgs->Usb4MonitorInfo));
#endif
  GpuLog('I', "zumadisp: QueryConnectionChange -> id %llu target %u status %u",
         pArgs->ConnectionChange.ConnectionChangeId, ZUMA_DISP_CHILD_UID,
         (ULONG)pArgs->ConnectionChange.ConnectionStatus);
  return STATUS_SUCCESS;
}

static NTSTATUS
ZumaDispDisplayDetectControl (_In_ CONST HANDLE hAdapter, IN_CONST_PDXGKARG_DISPLAYDETECTCONTROL pArgs)
{
  struct _GPU_DEVICE *Dev = (struct _GPU_DEVICE *)hAdapter;
  PZUMA_DISP          Disp = (Dev != NULL) ? Dev->ZumaDisp : NULL;
  ULONG               Type;
  ULONG               Target;

  if (Disp == NULL || pArgs == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  Type = (ULONG)pArgs->Type;
  Target = (ULONG)pArgs->TargetId;
  GpuLog('I', "zumadisp: detect control type=%u target=%u nonDestructive=%u",
         Type, Target, (ULONG)pArgs->NonDestructiveOnly);
  if (Type == 0u || Type > 4u) {
    return STATUS_INVALID_PARAMETER;
  }
  if (Type == 1u && Target != ZUMA_DISP_CHILD_UID) { /* DXGK_DDCT_POLLONE */
    return STATUS_INVALID_PARAMETER;
  }
  /* DXGK_DDCT_POLLONE=1, POLLALL=2, ENABLEHPD=3: report monitor connected.
     DISABLEHPD=4 leaves the already queued change alone. */
  if (Type >= 1u && Type <= 3u) {
    InterlockedExchange(&Disp->CchgPendingStatus, 10L); /* MonitorStatusConnected */
    InterlockedExchange(&Disp->CchgPending, 1);
    if (Dev->Iface.DxgkCbIndicateConnectorChange != NULL && Dev->DxgkDeviceHandle != NULL) {
      NTSTATUS St = Dev->Iface.DxgkCbIndicateConnectorChange(Dev->DxgkDeviceHandle);
      GpuLog('I', "zumadisp: detect control queued connected, indicate connector change -> 0x%08x", St);
    }
  }
  return STATUS_SUCCESS;
}

/* ---- SystemDisplay & PostDisplay Ownership ---- */

static NTSTATUS
ZumaDispSystemDisplayEnable (_In_ PVOID MiniportDeviceContext,
                             _In_ D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
                             _In_ PDXGKARG_SYSTEM_DISPLAY_ENABLE_FLAGS Flags,
                             _Out_ UINT *Width,
                             _Out_ UINT *Height,
                             _Out_ D3DDDIFORMAT *ColorFormat)
{
  struct _GPU_DEVICE *Dev = (struct _GPU_DEVICE *)MiniportDeviceContext;
  PZUMA_DISP          Disp = (Dev != NULL) ? Dev->ZumaDisp : NULL;
  UNREFERENCED_PARAMETER(TargetId);
  UNREFERENCED_PARAMETER(Flags);

  if (Disp == NULL || Disp->FbVa == NULL) {
    return STATUS_UNSUCCESSFUL;
  }
  if (Width != NULL) { *Width = Disp->Width; }
  if (Height != NULL) { *Height = Disp->Height; }
  if (ColorFormat != NULL) { *ColorFormat = D3DDDIFMT_A8R8G8B8; }
  return STATUS_SUCCESS;
}

static VOID
ZumaDispSystemDisplayWrite (_In_ PVOID MiniportDeviceContext,
                            _In_ PVOID Source,
                            _In_ UINT SourceWidth,
                            _In_ UINT SourceHeight,
                            _In_ UINT SourceStride,
                            _In_ UINT PositionX,
                            _In_ UINT PositionY)
{
  struct _GPU_DEVICE *Dev = (struct _GPU_DEVICE *)MiniportDeviceContext;
  PZUMA_DISP          Disp = (Dev != NULL) ? Dev->ZumaDisp : NULL;
  UINT                y, CopyW;

  if (Disp == NULL || Disp->FbVa == NULL || Source == NULL) {
    return;
  }
  if (PositionX >= Disp->Width || PositionY >= Disp->Height) {
    return;
  }
  CopyW = min(SourceWidth, Disp->Width - PositionX) * 4u;
  for (y = 0; y < SourceHeight && (PositionY + y) < Disp->Height; y++) {
    PUCHAR Dst = (PUCHAR)Disp->FbVa + (SIZE_T)(PositionY + y) * Disp->Pitch + (SIZE_T)PositionX * 4u;
    PUCHAR Src = (PUCHAR)Source + (SIZE_T)y * SourceStride;
    RtlCopyMemory(Dst, Src, CopyW);
  }
}

static NTSTATUS
ZumaDispStopDeviceAndReleasePostDisplayOwnership (_In_ PVOID MiniportDeviceContext,
                                                  _In_ D3DDDI_VIDEO_PRESENT_TARGET_ID TargetId,
                                                  _Out_ PDXGK_DISPLAY_INFORMATION DisplayInfo)
{
  struct _GPU_DEVICE *Dev = (struct _GPU_DEVICE *)MiniportDeviceContext;
  PZUMA_DISP          Disp = (Dev != NULL) ? Dev->ZumaDisp : NULL;
  UNREFERENCED_PARAMETER(TargetId);

  if (Disp != NULL && DisplayInfo != NULL) {
    *DisplayInfo = Disp->PostInfo;
  }
  if (Dev != NULL) {
    ZumaDispStop(Dev);
  }
  return STATUS_SUCCESS;
}

/* ---- DSIM0 OLED Brightness Control (google-shoreline DCS 0x51) ---- */

static const GUID ZumaGuidBrightness = {
  0xF5E57C29, 0x3D62, 0x4A91, { 0x9C, 0x4B, 0xC6, 0x9E, 0x2F, 0x2E, 0xA0, 0x52 }
};
/* Official WDK GUID_DEVINTERFACE_BRIGHTNESS {FDE5BBA4-B3F9-46FB-BDAA-0728CE3100B4} */
static const GUID ZumaGuidBrightnessReal = {
  0xFDE5BBA4, 0xB3F9, 0x46FB, { 0xBD, 0xAA, 0x07, 0x28, 0xCE, 0x31, 0x00, 0xB4 }
};

static VOID
ZumaDispBrightRef (_In_ PVOID Context)
{
  UNREFERENCED_PARAMETER(Context);
}

static VOID
ZumaDispDsimWriteDcs (_In_ PUCHAR DsimVa, _In_reads_(Len) CONST UCHAR *Data, _In_ ULONG Len)
{
  ULONG Spin, i;
  if (DsimVa == NULL || Data == NULL || Len == 0u) {
    return;
  }
  for (Spin = 0; Spin < 5000u; Spin++) {
    ULONG Fifo = READ_REGISTER_ULONG((PULONG)(DsimVa + 0x0068u));
    if ((Fifo & ((1u << 11) | (1u << 9))) == 0u) {
      break;
    }
    KeStallExecutionProcessor(10);
  }
  if (Len == 1u) {
    /* MIPI_DSI_DCS_SHORT_WRITE (0x05) */
    WRITE_REGISTER_ULONG((PULONG)(DsimVa + 0x0058u), 0x05u | ((ULONG)Data[0] << 8));
  } else if (Len == 2u) {
    /* MIPI_DSI_DCS_SHORT_WRITE_PARAM (0x15) */
    WRITE_REGISTER_ULONG((PULONG)(DsimVa + 0x0058u), 0x15u | ((ULONG)Data[0] << 8) | ((ULONG)Data[1] << 16));
  } else {
    /* MIPI_DSI_DCS_LONG_WRITE (0x39) */
    for (i = 0; i < Len; i += 4u) {
      ULONG Word = 0u;
      ULONG j;
      for (j = 0; j < 4u && (i + j) < Len; j++) {
        Word |= ((ULONG)Data[i + j] << (j * 8u));
      }
      WRITE_REGISTER_ULONG((PULONG)(DsimVa + 0x005Cu), Word);
    }
    KeMemoryBarrier();
    WRITE_REGISTER_ULONG((PULONG)(DsimVa + 0x0058u), 0x39u | (Len << 8));
  }
  KeStallExecutionProcessor(50);
}

static VOID
ZumaDispSetRefresh120Hz (_In_ PUCHAR DsimVa)
{
  /* Official panel-google-shoreline.c shoreline_change_frequency(120) + shoreline_update_te(120) */
  static const UCHAR KeyOnF0[]   = { 0xF0, 0x5A, 0x5A };
  static const UCHAR KeyOffF0[]  = { 0xF0, 0xA5, 0xA5 };
  static const UCHAR Mode120Hz[] = { 0x60, 0x00, 0x00 };
  static const UCHAR FreqUpd[]   = { 0xF7, 0x0F };
  static const UCHAR TeSel120[]  = { 0xB9, 0x31 };
  static const UCHAR TeGpara[]   = { 0xB0, 0x00, 0x10, 0xB9 };
  static const UCHAR TeWidth120[]= { 0xB9, 0x00, 0x44, 0x00, 0x0C };

  if (DsimVa == NULL) {
    return;
  }
  ZumaDispDsimWriteDcs(DsimVa, KeyOnF0, sizeof(KeyOnF0));
  ZumaDispDsimWriteDcs(DsimVa, Mode120Hz, sizeof(Mode120Hz));
  ZumaDispDsimWriteDcs(DsimVa, FreqUpd, sizeof(FreqUpd));
  ZumaDispDsimWriteDcs(DsimVa, KeyOffF0, sizeof(KeyOffF0));

  ZumaDispDsimWriteDcs(DsimVa, KeyOnF0, sizeof(KeyOnF0));
  ZumaDispDsimWriteDcs(DsimVa, TeSel120, sizeof(TeSel120));
  ZumaDispDsimWriteDcs(DsimVa, TeGpara, sizeof(TeGpara));
  ZumaDispDsimWriteDcs(DsimVa, TeWidth120, sizeof(TeWidth120));
  ZumaDispDsimWriteDcs(DsimVa, KeyOffF0, sizeof(KeyOffF0));

  GpuLog('I', "dsim0.hz: switched google-shoreline to 120Hz HS (0x60=00 00, TE sel=0x31 width=00 44 00 0c)");
}

static NTSTATUS
ZumaDispSetBrightnessInternal (_In_ PZUMA_DISP Disp, _In_ UCHAR Level)
{
  ULONG Dbv;
  ULONG Word;
  ULONG Spin;

  if (Disp == NULL) {
    return STATUS_INVALID_PARAMETER;
  }
  if (Level > 100u) {
    Level = 100u;
  }
  Disp->BrightnessLevel = Level;
  if (Disp->DsimVa == NULL) {
    return STATUS_UNSUCCESSFUL;
  }
  /* Map 0..100% -> 260..2047 (safe visible floor for google-shoreline; avoids blanking at <=10%) */
  Dbv = 260u + ((ULONG)Level * 1787u) / 100u;
  Word = 0x51u | (((Dbv >> 8) & 0xFFu) << 8) | ((Dbv & 0xFFu) << 16);

  for (Spin = 0; Spin < 5000u; Spin++) {
    ULONG Fifo = READ_REGISTER_ULONG((PULONG)(Disp->DsimVa + 0x0068u));
    if ((Fifo & ((1u << 11) | (1u << 9))) == 0u) {
      break;
    }
    KeStallExecutionProcessor(10);
  }
  WRITE_REGISTER_ULONG((PULONG)(Disp->DsimVa + 0x005Cu), Word);
  KeMemoryBarrier();
  /* MIPI_DSI_DCS_LONG_WRITE (0x39), WC = 3 bytes */
  WRITE_REGISTER_ULONG((PULONG)(Disp->DsimVa + 0x0058u), 0x39u | (3u << 8));
  GpuLog('I', "dsim0.bright: level=%u%% dbv=0x%04x word=0x%08x", (ULONG)Level, Dbv, Word);
  return STATUS_SUCCESS;
}

static NTSTATUS
ZumaDispGetPossibleBrightness (_In_ PVOID Context,
                               _In_ ULONG BufferSize,
                               _Out_ PUCHAR LevelCount,
                               _Out_writes_bytes_(BufferSize) PUCHAR BrightnessLevels)
{
  ULONG i;
  UNREFERENCED_PARAMETER(Context);
  if (LevelCount == NULL || BrightnessLevels == NULL || BufferSize < 101u) {
    return STATUS_BUFFER_TOO_SMALL;
  }
  *LevelCount = 101u;
  for (i = 0; i < 101u; i++) {
    BrightnessLevels[i] = (UCHAR)i;
  }
  return STATUS_SUCCESS;
}

static NTSTATUS
ZumaDispSetBrightness (_In_ PVOID Context, _In_ UCHAR Brightness)
{
  struct _GPU_DEVICE *Dev = (struct _GPU_DEVICE *)Context;
  if (Dev == NULL || Dev->ZumaDisp == NULL) {
    return STATUS_UNSUCCESSFUL;
  }
  return ZumaDispSetBrightnessInternal(Dev->ZumaDisp, Brightness);
}

static NTSTATUS
ZumaDispGetBrightness (_In_ PVOID Context, _Out_ PUCHAR Brightness)
{
  struct _GPU_DEVICE *Dev = (struct _GPU_DEVICE *)Context;
  if (Dev == NULL || Dev->ZumaDisp == NULL || Brightness == NULL) {
    return STATUS_UNSUCCESSFUL;
  }
  *Brightness = Dev->ZumaDisp->BrightnessLevel;
  return STATUS_SUCCESS;
}

NTSTATUS
ZumaDispQueryBrightnessInterface (_In_ struct _GPU_DEVICE *Dev,
                                  _In_ PQUERY_INTERFACE QueryInterface)
{
  PDXGK_BRIGHTNESS_INTERFACE Bi;

  UNREFERENCED_PARAMETER(ZumaGuidBrightness);
  if (Dev == NULL || Dev->ZumaDisp == NULL || QueryInterface == NULL ||
      QueryInterface->InterfaceType == NULL) {
    return STATUS_NOT_SUPPORTED;
  }
  if (!IsEqualGUID(QueryInterface->InterfaceType, &ZumaGuidBrightnessReal)) {
    return STATUS_NOT_SUPPORTED;
  }
  if (QueryInterface->Version != DXGK_BRIGHTNESS_INTERFACE_VERSION_1 ||
      QueryInterface->Interface == NULL ||
      QueryInterface->Size < sizeof(DXGK_BRIGHTNESS_INTERFACE)) {
    GpuLog('W', "dsim0.bright: QueryInterface ver=%u size=%u (want ver=1 size=%Iu)",
           (ULONG)QueryInterface->Version, (ULONG)QueryInterface->Size, sizeof(DXGK_BRIGHTNESS_INTERFACE));
    return STATUS_NOT_SUPPORTED;
  }
  Bi = (PDXGK_BRIGHTNESS_INTERFACE)QueryInterface->Interface;
  Bi->Size = (USHORT)sizeof(DXGK_BRIGHTNESS_INTERFACE);
  Bi->Version = DXGK_BRIGHTNESS_INTERFACE_VERSION_1;
  Bi->Context = Dev;
  Bi->InterfaceReference = ZumaDispBrightRef;
  Bi->InterfaceDereference = ZumaDispBrightRef;
  Bi->GetPossibleBrightness = ZumaDispGetPossibleBrightness;
  Bi->SetBrightness = ZumaDispSetBrightness;
  Bi->GetBrightness = ZumaDispGetBrightness;
  GpuLog('I', "dsim0.bright: DXGK_BRIGHTNESS_INTERFACE v1 handed out!");
  return STATUS_SUCCESS;
}

/* ---- Hook table ---- */

VOID
ZumaDispHookDdi (_Inout_ PDRIVER_INITIALIZATION_DATA Init)
{
  Init->DxgkDdiIsSupportedVidPn = ZumaDispIsSupportedVidPn;
  Init->DxgkDdiEnumVidPnCofuncModality = ZumaDispEnumVidPnCofuncModality;
  Init->DxgkDdiRecommendFunctionalVidPn = ZumaDispRecommendFunctionalVidPn;
  Init->DxgkDdiSetVidPnSourceVisibility = ZumaDispSetVidPnSourceVisibility;
  Init->DxgkDdiCommitVidPn = ZumaDispCommitVidPn;
  Init->DxgkDdiUpdateActiveVidPnPresentPath = ZumaDispUpdateActiveVidPnPresentPath;
  Init->DxgkDdiQueryVidPnHWCapability = ZumaDispQueryVidPnHWCapability;
  Init->DxgkDdiRecommendMonitorModes = ZumaDispRecommendMonitorModes;
  Init->DxgkDdiSetVidPnSourceAddress = ZumaDispSetVidPnSourceAddress;
  Init->DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay = ZumaDispSetVidPnSourceAddressWithMpo;
  Init->DxgkDdiSetVidPnSourceAddressWithMultiPlaneOverlay3 = ZumaDispSetVidPnSourceAddressWithMpo3;
  Init->DxgkDdiGetScanLine = ZumaDispGetScanLine;
  Init->DxgkDdiSetPointerPosition = ZumaDispSetPointerPosition;
  Init->DxgkDdiSetPointerShape = ZumaDispSetPointerShape;
  Init->DxgkDdiSystemDisplayEnable = ZumaDispSystemDisplayEnable;
  Init->DxgkDdiSystemDisplayWrite = ZumaDispSystemDisplayWrite;
  Init->DxgkDdiStopDeviceAndReleasePostDisplayOwnership = ZumaDispStopDeviceAndReleasePostDisplayOwnership;
  Init->DxgkDdiGetChildContainerId = ZumaDispGetChildContainerId;
  Init->DxgkDdiUpdateMonitorLinkInfo = ZumaDispUpdateMonitorLinkInfo;
  Init->DxgkDdiControlModeBehavior = ZumaDispControlModeBehavior;
  Init->DxgkDdiSetTargetContentType = ZumaDispSetTargetContentType;
  Init->DxgkDdiSetTargetGamma = ZumaDispSetTargetGamma;
  Init->DxgkDdiGetMultiPlaneOverlayCaps = ZumaDispGetMultiPlaneOverlayCaps;
  Init->DxgkDdiCheckMultiPlaneOverlaySupport3 = ZumaDispCheckMultiPlaneOverlaySupport3;
  Init->DxgkDdiSetTimingsFromVidPn = ZumaDispSetTimingsFromVidPn;
  Init->DxgkDdiQueryConnectionChange = ZumaDispQueryConnectionChange;
  Init->DxgkDdiDisplayDetectControl = ZumaDispDisplayDetectControl;
  GpuLog('I', "zumadisp: Display DDIs hooked (ZumaDisplay=1)");
}

/* ---- Start / Stop ---- */

NTSTATUS
ZumaDispStart (_Inout_ struct _GPU_DEVICE *Dev,
               _Out_ PULONG NumberOfVideoPresentSources,
               _Out_ PULONG NumberOfChildren)
{
  PZUMA_DISP        Disp;
  OBJECT_ATTRIBUTES Oa;
  NTSTATUS          St;

  if (Dev == NULL) {
    return STATUS_INVALID_PARAMETER;
  }

  Disp = (PZUMA_DISP)ExAllocatePoolZero(NonPagedPoolNx, sizeof(ZUMA_DISP), ZUMA_DISP_TAG);
  if (Disp == NULL) {
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  Disp->Dev = Dev;
  Disp->Visible = TRUE;
  Disp->PendingOffset = -1LL;
  ExInitializeFastMutex(&Disp->SlotLock);
  KeInitializeEvent(&Disp->FlipEvent, SynchronizationEvent, FALSE);
  KeInitializeEvent(&Disp->StopEvent, NotificationEvent, FALSE);
  KeInitializeDpc(&Disp->FlipDpc, ZumaDispFlipDpc, Disp);
  Disp->StartQpc = KeQueryPerformanceCounter(&Disp->QpcFreq);

  /* Acquire POST display ownership from UEFI GOP / BasicDisplay */
  if (Dev->Iface.DxgkCbAcquirePostDisplayOwnership != NULL && Dev->DxgkDeviceHandle != NULL) {
    St = Dev->Iface.DxgkCbAcquirePostDisplayOwnership(Dev->DxgkDeviceHandle, &Disp->PostInfo);
    GpuLog('I', "zumadisp: AcquirePostDisplayOwnership -> 0x%08x pa=0x%llx %ux%u pitch=%u fmt=%u",
           St, (ULONGLONG)Disp->PostInfo.PhysicAddress.QuadPart,
           Disp->PostInfo.Width, Disp->PostInfo.Height, Disp->PostInfo.Pitch, (ULONG)Disp->PostInfo.ColorFormat);
  }

  if (Disp->PostInfo.PhysicAddress.QuadPart == 0 || Disp->PostInfo.Width == 0 || Disp->PostInfo.Height == 0) {
    Disp->PostInfo.Width = ZUMA_DISP_FALLBACK_W;
    Disp->PostInfo.Height = ZUMA_DISP_FALLBACK_H;
    Disp->PostInfo.Pitch = ZUMA_DISP_FALLBACK_PITCH;
    Disp->PostInfo.ColorFormat = D3DDDIFMT_A8R8G8B8;
    Disp->PostInfo.PhysicAddress.QuadPart = (LONGLONG)ZUMA_DISP_FALLBACK_PA;
    Disp->PostInfo.TargetId = ZUMA_DISP_CHILD_UID;
    Disp->PostInfo.AcpiId = 0;
    GpuLog('W', "zumadisp: using fallback GOP params pa=0x%llx %ux%u pitch=%u",
           ZUMA_DISP_FALLBACK_PA, Disp->PostInfo.Width, Disp->PostInfo.Height, Disp->PostInfo.Pitch);
  }

  Disp->Width = Disp->PostInfo.Width;
  Disp->Height = Disp->PostInfo.Height;
  Disp->Pitch = (Disp->PostInfo.Pitch != 0) ? Disp->PostInfo.Pitch : (Disp->Width * 4u);
  Disp->FbPhys = Disp->PostInfo.PhysicAddress;
  Disp->FbSize = (SIZE_T)Disp->Pitch * (SIZE_T)Disp->Height;

  Disp->FbVa = MmMapIoSpaceEx(Disp->FbPhys, Disp->FbSize, PAGE_READWRITE | PAGE_WRITECOMBINE);
  if (Disp->FbVa == NULL) {
    Disp->FbVa = MmMapIoSpace(Disp->FbPhys, Disp->FbSize, MmWriteCombined);
  }
  if (Disp->FbVa == NULL) {
    GpuLog('E', "zumadisp: MmMapIoSpace(WC) failed for pa=0x%llx size=0x%Ix",
           (ULONGLONG)Disp->FbPhys.QuadPart, Disp->FbSize);
    ExFreePoolWithTag(Disp, ZUMA_DISP_TAG);
    return STATUS_INSUFFICIENT_RESOURCES;
  }

  Disp->VsyncTimer = ExAllocateTimer(ZumaDispVsyncTimerCallback, Disp, EX_TIMER_HIGH_RESOLUTION);
  if (Disp->VsyncTimer == NULL) {
    GpuLog('W', "zumadisp: ExAllocateTimer(HIGH_RES) failed, trying normal timer");
    Disp->VsyncTimer = ExAllocateTimer(ZumaDispVsyncTimerCallback, Disp, 0);
  }

  InitializeObjectAttributes(&Oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
  St = PsCreateSystemThread(&Disp->FlipThreadHandle, THREAD_ALL_ACCESS, &Oa, NULL, NULL, ZumaDispFlipWorker, Disp);
  if (NT_SUCCESS(St)) {
    (VOID)ObReferenceObjectByHandle(Disp->FlipThreadHandle, THREAD_ALL_ACCESS, *PsThreadType,
                                    KernelMode, (PVOID *)&Disp->FlipThread, NULL);
    ZwClose(Disp->FlipThreadHandle);
    Disp->FlipThreadHandle = NULL;
  } else {
    GpuLog('E', "zumadisp: PsCreateSystemThread failed -> 0x%08x", St);
    if (Disp->VsyncTimer != NULL) {
      ExDeleteTimer(Disp->VsyncTimer, TRUE, TRUE, NULL);
    }
    MmUnmapIoSpace(Disp->FbVa, Disp->FbSize);
    ExFreePoolWithTag(Disp, ZUMA_DISP_TAG);
    return St;
  }

  Disp->Enabled = TRUE;
  Dev->ZumaDisp = Disp;
  *NumberOfVideoPresentSources = 1;
  *NumberOfChildren = 1;
  GpuLog('I', "zumadisp: started OK pa=0x%llx va=%p %ux%u pitch=%u fbsize=0x%Ix",
         (ULONGLONG)Disp->FbPhys.QuadPart, Disp->FbVa, Disp->Width, Disp->Height, Disp->Pitch, Disp->FbSize);

  /* Map DECON0 main + active DPUF0.L0 and check for hardware DECON0 VSync IRQ (GSIV 275/273) */
  if (Dev->IrqCreated >= 4u) {
    Disp->HaveHwVsyncIrq = TRUE;
    GpuLog('I', "decon0.vsync: HW IRQ mode ENABLED (irqs=%u)", Dev->IrqCreated);
  } else {
    Disp->HaveHwVsyncIrq = FALSE;
    GpuLog('I', "decon0.vsync: software timer mode (irqs=%u, rebuild UEFI for GSIV 275/273)", Dev->IrqCreated);
  }
  {
    /* Map ACPM channel 0 persistently for dynamic idle/active DVFS scaling */
    PHYSICAL_ADDRESS SramPa, MboxPa;
    PUCHAR Sram, Mbox;
    SramPa.QuadPart = 0x15700000LL;
    MboxPa.QuadPart = 0x15110000LL;
    Sram = (PUCHAR)MmMapIoSpaceEx(SramPa, 0x58000u, PAGE_READWRITE | PAGE_NOCACHE);
    Mbox = (PUCHAR)MmMapIoSpaceEx(MboxPa, 0x1000u, PAGE_READWRITE | PAGE_NOCACHE);
    if (Sram != NULL && Mbox != NULL) {
      ULONG ChansOff = READ_REGISTER_ULONG((PULONG)(Sram + 0xA000u + 0x08u));
      ULONG NumChans = READ_REGISTER_ULONG((PULONG)(Sram + 0xA000u + 0x18u));
      ULONG Ch0Desc = 0, ci;
      if (ChansOff != 0 && ChansOff < 0x50000u && NumChans != 0 && NumChans <= 32u) {
        for (ci = 0; ci < NumChans; ci++) {
          ULONG Off = ChansOff + ci * 0x48u;
          if (Off + 0x48u > 0x58000u) { break; }
          if (READ_REGISTER_ULONG((PULONG)(Sram + Off)) == 0u) {
            Ch0Desc = Off;
            break;
          }
        }
      }
      if (Ch0Desc != 0u) {
        Disp->AcpmSramVa = Sram;
        Disp->AcpmMboxVa = Mbox;
        Disp->AcpmSeq = 10u;
        Disp->AcpmLastActiveQpc = KeQueryPerformanceCounter(NULL).QuadPart;
        Disp->AcpmLastFlipSeen = InterlockedCompareExchange(&Disp->FlipCount, 0, 0);
        KeMemoryBarrier();
        Disp->AcpmCh0Desc = Ch0Desc;
        ZumaDispApplyDvfsProfile(Disp, TRUE);
      } else {
        MmUnmapIoSpace(Sram, 0x58000u);
        MmUnmapIoSpace(Mbox, 0x1000u);
      }
    } else {
      if (Sram != NULL) { MmUnmapIoSpace(Sram, 0x58000u); }
      if (Mbox != NULL) { MmUnmapIoSpace(Mbox, 0x1000u); }
    }
  }

  {
    PHYSICAL_ADDRESS Pa, Low, High, Boundary;
    Pa.QuadPart = 0x19470000LL;
    Disp->DeconVa = (PUCHAR)MmMapIoSpaceEx(Pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
    Pa.QuadPart = 0x19900000LL;
    Disp->DppL0Va = (PUCHAR)MmMapIoSpaceEx(Pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
    Pa.QuadPart = 0x19440000LL;
    Disp->DsimVa = (PUCHAR)MmMapIoSpaceEx(Pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
    Disp->BrightnessLevel = 80u;
    if (Disp->DsimVa != NULL) {
      GpuLog('I', "dsim0.bright: mapped DSIM0 0x19440000 va=%p (init brightness=%u%%)",
             Disp->DsimVa, (ULONG)Disp->BrightnessLevel);
      ZumaDispSetRefresh120Hz(Disp->DsimVa);
    }
    Low.QuadPart = 0;
    High.QuadPart = 0xFFFFFFFFLL;
    Boundary.QuadPart = 0;
    Disp->BackFbVa = MmAllocateContiguousMemorySpecifyCacheNode(
        Disp->FbSize, Low, High, Boundary, MmWriteCombined, MM_ANY_NODE_OK);
    if (Disp->BackFbVa != NULL) {
      Disp->BackFbPhys = MmGetPhysicalAddress(Disp->BackFbVa);
    }
    if (Disp->DeconVa != NULL && Disp->DppL0Va != NULL && Disp->BackFbVa != NULL &&
        Disp->BackFbPhys.HighPart == 0 && Disp->FbPhys.HighPart == 0) {
      RtlCopyMemory(Disp->BackFbVa, Disp->FbVa, Disp->FbSize);
      KeMemoryBarrier();
      Disp->FrontBuf = 0u;
      Disp->HwFlipEnabled = TRUE;
      GpuLog('I', "decon0.hwflip: ENABLED front=0x%08x back=0x%08x size=0x%Ix",
             Disp->FbPhys.LowPart, Disp->BackFbPhys.LowPart, Disp->FbSize);
    } else {
      GpuLog('W', "decon0.hwflip: disabled (decon=%p l0=%p back=%p backPa=0x%llx)",
             Disp->DeconVa, Disp->DppL0Va, Disp->BackFbVa, (ULONGLONG)Disp->BackFbPhys.QuadPart);
    }

    /* Allocate 96 MiB contiguous <4GB VRAM pool for zero-copy Segment 2 scanouts (fits 9x 1080x2400) */
    Disp->ScanPoolSize = 96u * 1024u * 1024u;
    Disp->ScanPoolVa = MmAllocateContiguousMemorySpecifyCacheNode(
        Disp->ScanPoolSize, Low, High, Boundary, MmWriteCombined, MM_ANY_NODE_OK);
    if (Disp->ScanPoolVa != NULL) {
      Disp->ScanPoolPhys = MmGetPhysicalAddress(Disp->ScanPoolVa);
      if (Disp->ScanPoolPhys.HighPart != 0) {
        MmFreeContiguousMemorySpecifyCache(Disp->ScanPoolVa, Disp->ScanPoolSize, MmWriteCombined);
        Disp->ScanPoolVa = NULL;
      } else {
        RtlZeroMemory(Disp->ScanPoolVa, Disp->ScanPoolSize);
        GpuLog('I', "decon0.zerocopy: Segment 2 pool READY pa=0x%08x size=0x%Ix (%Iu MiB)",
               Disp->ScanPoolPhys.LowPart, Disp->ScanPoolSize, Disp->ScanPoolSize / (1024u * 1024u));
      }
    } else {
      GpuLog('W', "decon0.zerocopy: failed to allocate 96 MiB contiguous <4GB Segment 2 pool, trying 64 MiB");
      Disp->ScanPoolSize = 64u * 1024u * 1024u;
      Disp->ScanPoolVa = MmAllocateContiguousMemorySpecifyCacheNode(
          Disp->ScanPoolSize, Low, High, Boundary, MmWriteCombined, MM_ANY_NODE_OK);
      if (Disp->ScanPoolVa != NULL) {
        Disp->ScanPoolPhys = MmGetPhysicalAddress(Disp->ScanPoolVa);
        if (Disp->ScanPoolPhys.HighPart != 0) {
          MmFreeContiguousMemorySpecifyCache(Disp->ScanPoolVa, Disp->ScanPoolSize, MmWriteCombined);
          Disp->ScanPoolVa = NULL;
        } else {
          RtlZeroMemory(Disp->ScanPoolVa, Disp->ScanPoolSize);
          GpuLog('I', "decon0.zerocopy: Segment 2 pool READY pa=0x%08x size=0x%Ix (%Iu MiB)",
                 Disp->ScanPoolPhys.LowPart, Disp->ScanPoolSize, Disp->ScanPoolSize / (1024u * 1024u));
        }
      }
    }
  }

  if (Dev->Iface.DxgkCbIndicateChildStatus != NULL && Dev->DxgkDeviceHandle != NULL) {
    DXGK_CHILD_STATUS ChildStatus;
    NTSTATUS          CbSt;

    RtlZeroMemory(&ChildStatus, sizeof(ChildStatus));
    ChildStatus.Type = StatusConnection;
    ChildStatus.ChildUid = ZUMA_DISP_CHILD_UID;
    ChildStatus.HotPlug.Connected = TRUE;
    CbSt = Dev->Iface.DxgkCbIndicateChildStatus(Dev->DxgkDeviceHandle, &ChildStatus);
    GpuLog('I', "zumadisp: indicate child %u connected -> 0x%08x", ZUMA_DISP_CHILD_UID, CbSt);
  } else {
    GpuLog('W', "zumadisp: cannot indicate child status (cb=%p handle=%p)",
           Dev->Iface.DxgkCbIndicateChildStatus, Dev->DxgkDeviceHandle);
  }

  return STATUS_SUCCESS;
}

VOID
ZumaDispStop (_Inout_ struct _GPU_DEVICE *Dev)
{
  PZUMA_DISP Disp = (Dev != NULL) ? Dev->ZumaDisp : NULL;

  if (Disp == NULL) {
    return;
  }
  Disp->Stopping = TRUE;
  Disp->Enabled = FALSE;
  ZumaDispBltStop();
  InterlockedExchange(&Disp->VsyncEnabled, 0);
  if (Disp->HaveHwVsyncIrq && Disp->DeconVa != NULL) {
    WRITE_REGISTER_ULONG((PULONG)(Disp->DeconVa + 0x0060u), 0u);
    WRITE_REGISTER_ULONG((PULONG)(Disp->DeconVa + 0x0064u), 0u);
    WRITE_REGISTER_ULONG((PULONG)(Disp->DeconVa + 0x0074u), (1u << 16));
    WRITE_REGISTER_ULONG((PULONG)(Disp->DeconVa + 0x0070u), (1u << 12) | (1u << 13));
  }

  if (Disp->VsyncTimer != NULL) {
    ExDeleteTimer(Disp->VsyncTimer, TRUE, TRUE, NULL);
    Disp->VsyncTimer = NULL;
  }

  KeSetEvent(&Disp->StopEvent, IO_NO_INCREMENT, FALSE);
  if (Disp->FlipThread != NULL) {
    KeWaitForSingleObject(Disp->FlipThread, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject(Disp->FlipThread);
    Disp->FlipThread = NULL;
  }

  if (Disp->HwFlipEnabled && Disp->DeconVa != NULL && Disp->DppL0Va != NULL && Disp->FbPhys.HighPart == 0) {
    /* Always restore DECON0/DPUF0.L0 to UEFI GOP 0xFAC00000 + 1080 width before freeing buffers */
    WRITE_REGISTER_ULONG((PULONG)(Disp->DppL0Va + 0x0010), Disp->Width);
    WRITE_REGISTER_ULONG((PULONG)(Disp->DppL0Va + 0x0050), 0u);
    WRITE_REGISTER_ULONG((PULONG)(Disp->DppL0Va + 0x0040), Disp->FbPhys.LowPart);
    WRITE_REGISTER_ULONG((PULONG)(Disp->DeconVa + 0x0050), (1u << 31) | (1u << 5));
    KeStallExecutionProcessor(20000); /* wait >1 VBlank (20 ms) before freeing contiguous buffers */
    Disp->HwFlipEnabled = FALSE;
  }
  if (Disp->ScanPoolVa != NULL) {
    MmFreeContiguousMemorySpecifyCache(Disp->ScanPoolVa, Disp->ScanPoolSize, MmWriteCombined);
    Disp->ScanPoolVa = NULL;
  }
  if (Disp->BackFbVa != NULL) {
    MmFreeContiguousMemorySpecifyCache(Disp->BackFbVa, Disp->FbSize, MmWriteCombined);
    Disp->BackFbVa = NULL;
  }
  if (Disp->AcpmCh0Desc != 0u) {
    Disp->AcpmCh0Desc = 0u;
    KeMemoryBarrier();
  }
  if (Disp->AcpmSramVa != NULL) {
    MmUnmapIoSpace(Disp->AcpmSramVa, 0x58000u);
    Disp->AcpmSramVa = NULL;
  }
  if (Disp->AcpmMboxVa != NULL) {
    MmUnmapIoSpace(Disp->AcpmMboxVa, 0x1000u);
    Disp->AcpmMboxVa = NULL;
  }
  if (Disp->DsimVa != NULL) {
    MmUnmapIoSpace(Disp->DsimVa, 0x1000);
    Disp->DsimVa = NULL;
  }
  if (Disp->DppL0Va != NULL) {
    MmUnmapIoSpace(Disp->DppL0Va, 0x1000);
    Disp->DppL0Va = NULL;
  }
  if (Disp->DeconVa != NULL) {
    MmUnmapIoSpace(Disp->DeconVa, 0x1000);
    Disp->DeconVa = NULL;
  }

  if (Disp->FbVa != NULL) {
    MmUnmapIoSpace(Disp->FbVa, Disp->FbSize);
    Disp->FbVa = NULL;
  }

  GpuLog('I', "zumadisp: stopped (flips=%ld copies=%ld misses=%ld vsync=%ld maps=%ld unmaps=%ld)",
         Disp->FlipCount, Disp->CopyCount, Disp->CopyMissCount, Disp->VsyncCount, Disp->MapCount, Disp->UnmapCount);
  Dev->ZumaDisp = NULL;
  ExFreePoolWithTag(Disp, ZUMA_DISP_TAG);
}

#endif /* ZUMA_MALI_G715 */
