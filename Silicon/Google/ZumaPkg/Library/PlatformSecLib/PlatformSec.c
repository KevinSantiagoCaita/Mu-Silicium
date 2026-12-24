/** @file
  Zuma (Tensor G3 / shiba) platform SEC hooks.

  Logs every milestone to ramoops (0xFD3FF000 + 0x3FF000) and paints the
  framebuffer so early-boot progress is visible even if the framebuffer
  address differs from bluejay.

  SPDX-License-Identifier: BSD-2-Clause-Patent
**/

#include <Library/DebugLib.h>
#include <Library/IoLib.h>
#include <Library/MemoryMapHelperLib.h>
#include <Library/PlatformSecLib.h>

#include <Zuma.h>

#define WTCON_ENABLE  (1U << 5)
#define WTCON_RSTEN   (1U << 0)
#define WTCON_STOP    (WTCON_ENABLE | WTCON_RSTEN)

STATIC
VOID
ZumaPaintFramebuffer (
  IN UINT32  Colour
  )
{
  volatile UINT32  *Framebuffer;
  UINTN            Index;
  UINTN            Count;

  Framebuffer = (volatile UINT32 *)(UINTN)ZUMA_FRAMEBUFFER_BASE;
  Count       = ZUMA_FRAMEBUFFER_SIZE / sizeof (UINT32);

  for (Index = 0; Index < Count; Index++) {
    Framebuffer[Index] = Colour;
  }
}

STATIC
VOID
ZumaStopWatchdog (
  IN CONST CHAR8  *RegionName,
  IN UINT32        StageTag
  )
{
  EFI_STATUS                   Status;
  EFI_MEMORY_REGION_DESCRIPTOR Region;
  UINT32                       Value;

  Status = LocateMemoryRegionByName ((CHAR8 *)RegionName, &Region);
  if (EFI_ERROR (Status)) {
    ZumaLogMark (StageTag, 0xDEAD0001);
    return;
  }

  Value = MmioRead32 ((UINTN)Region.Address);
  ZumaLogMark (StageTag, Value);
  if ((Value & WTCON_STOP) != 0) {
    MmioWrite32 ((UINTN)Region.Address, Value & ~WTCON_STOP);
    ZumaLogMark (StageTag + 1, MmioRead32 ((UINTN)Region.Address));
  }
}

STATIC
VOID
ZumaRearmDeconTrigger (
  VOID
  )
{
  EFI_STATUS                   Status;
  EFI_MEMORY_REGION_DESCRIPTOR Region;

  Status = LocateMemoryRegionByName ("DRM Decon", &Region);
  if (EFI_ERROR (Status)) {
    ZumaLogMark (0x12, 0xDEAD0002);
    return;
  }

  ZumaLogMark (0x12, MmioRead32 ((UINTN)Region.Address + ZUMA_DECON_TRIG_CON));
  MmioWrite32 ((UINTN)Region.Address + ZUMA_DECON_TRIG_CON, ZUMA_DECON_TRIG_EN);
  ZumaLogMark (0x13, MmioRead32 ((UINTN)Region.Address + ZUMA_DECON_TRIG_CON));
}

VOID
PlatformInitialize (
  VOID
  )
{
  ZumaRamoopsReset ();
  ZumaRamoopsWrite ((CONST UINT8 *)"=== Zuma UEFI (shiba) boot ===\n", 31);
  ZumaLogMark (0x01, 0xCAFEBABE);
  ZumaPaintFramebuffer (0x00FF0000); // Stage A: red
  ZumaRearmDeconTrigger ();
  ZumaPaintFramebuffer (0x0000FF00); // Stage B: green
  ZumaStopWatchdog ("Watchdog CL0", 0x20);
  ZumaStopWatchdog ("Watchdog CL1", 0x22);
  ZumaPaintFramebuffer (0x000000FF); // Stage C: blue
  ZumaLogMark (0x02, 0x000000FF);
}
