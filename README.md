# Project Silicium UEFI for ARM64-Based Devices

<!-- ![Banner](https://github.com/Project-Silicium/Mu-Silicium/blob/main/Resources/Pictures/Banner.png) -->

## Google Pixel 8 (`shiba` / Tensor G3 `zuma`) Bring-Up

> **Branch layout:** All Pixel 8 (`shiba`) work lives on the [`shiba`](https://github.com/KevinSantiagoCaita/Mu-Silicium/tree/shiba) branch. `main` is kept clean at the upstream base.

Target: **Google Pixel 8 (`shiba`, Tensor G3 `zuma`)** running **native Windows 11 24H2 ARM64** from an over-USB Windows image via non-destructive RAM boot (`fastboot boot Mu-shiba.img`). No flashing or repartitioning is required.

### Current Progress

| Stage | Milestone | Status |
| :--- | :--- | :--- |
| 1 | Minimal `shiba` UEFI / BDS console & framebuffer | Done |
| 2 | DWC3/xHCI USB Host mode (High-Speed) + bulk SCSI transfers | Done |
| 3–4 | Minimal Zuma ACPI tables + Win11 24H2 ESP/`boot.wim` + `BOOTAA64.EFI` | Done |
| 5 | `winload.efi` post-`ExitBootServices()` handoff into `ntoskrnl.exe` | Done |
| 6 | `ntoskrnl.exe` Phase 0/1, `HalInitSystem` (GICv3 + Generic Timer), WinRE/WinPE, native `usbxhci.sys` USB Host | Done |
| 7 | Cleanup debug bars/hex/hooks, retain permanent Tensor G3 fixes | Done (`ZUMA_DEBUG_BARS`) |
| 8 | Open all 9 Tensor G3 CPU cores (`MADT`/`DSDT`/EL2/SError/SVE fixes) and boot into Windows 11 desktop | Done |
| 9 | Full Windows 11 24H2 ARM64 desktop, over-USB storage + NCM networking | Done |
| 10 | Native touchscreen driver (`ZumaTouch`) — Goodix Berlin-D (`GT9916R`) over USI2/SPI20 + VHF | Done & live-verified (`ZumaTouch_t8_250hz.sys`) |
| 11 | Mali-G715 GPU acceleration — `rk3588gpu.sys` WDDM 3.0 + Vulkan 1.4 + D3D11.1 + D3D12 (FL11_0, SM6.9) | Done & live-verified |
| 12 | UEFI RAM unlock (`~6.7 GiB` total physical) + Tensor G3 CPU DVFS boost (`1704 / 2367 / 2916 MHz`) | Done & live-verified |
| 13 | Native display output (`DECON0`/`DPUF0.L0` scanout + 120 Hz VSync + brightness inside `rk3588gpu.sys`) | Done & live-verified |
| 14 | D3D10/11 + `pan_blend` disk cache (`MESA_SHADER_CACHE_DIR`) + `ci55` (`MaxQueuedFlipOnVSync=2`) | Done & live-verified |
| 15 | Strictly read-only internal UFS 3.1 Storport miniport driver (`ZumaUfs.sys`, `ACPI\ZUMAUFS0`, `0x13200000`) | In progress (`v22`, DMA stall investigation) |
| 16 | x64/x86 game UMDs (ARM64X) for Prism games, power/PMIC/audio drivers | Planned |

**Latest verified milestone:**
- **Windows 11 Pro 24H2 ARM64 desktop** boots persistently from the USB-attached Windows image to the desktop with native `usbxhci.sys`, Mali-G715 WDDM acceleration, and native `DECON0`/`DPUF0.L0` scanout (120 Hz VSync + brightness).
- **RAM (live):** `6,850 MiB` total physical (`TotalPhysicalMemory`), up from `4,060 MiB`, using verified clean high/low System RAM slices and reusable DTB CMA pools (`High RAM` `0x884000000..0x9B2600000`, `High CMA 0/1`, clean low-bank slices), while excluding pKVM and `nomap`/non-reusable secure pools.
- **CPU (live, via ACPM channel 0 `FREQ_REQ`):** 4× `1704 MHz`, 4× `2367/2368 MHz`, 1× `2916 MHz` (up from `1.06–1.33 GHz` UEFI defaults).
- **Touchscreen (live-verified):** `ZumaTouch_t8_250hz.sys` enumerates Goodix Berlin-D (`GT9916R`) over USI2/SPI20 and injects native HID multitouch via VHF. Required setting `USI_OPTION` (`0xC8`) bit 0 (`USIO_MASTER`) with `USI_HWACG_CLKREQ_ON` (`0x03`) so `CH_CFG` bit 4 stays master, and fixing `ic_info_misc` offsets (`touch_data_addr` at `44`, `point_struct_len` at `50`) -> `touch_data_addr=0x00010308`, `point_struct_len=14`, `probe_stage=5 (VHF_RUN)`.
- **GPU & Display (live-verified):** `rk3588gpu_zdisp_ci55.sys` (active `ImagePath`, `MaxQueuedFlipOnVSync=2`; `ci52` retained as rollback) drives Mali-G715 MC7 (`arch 11.8.10`, `GpuId=0xB8A21020`) with `DECON0`/`DPUF0.L0` scanout, 120 Hz VSync, brightness, Vulkan 1.4, D3D11.1, and D3D12 (`D3D12CreateDevice FL=0xB000`, shader model 6.9, GPU copy+fence readback `PASS` via `d3d12probe.exe`).
- **D3D10/11 + `pan_blend` disk cache (live-verified):** Enabled in `Drivers/ZumaMaliMesa/apply_v11.py` (`5e400df`) and installed at `C:\ZumaMaliWddm\rk3588gpu_umd.dll` (`17,085,952` bytes) with `MESA_SHADER_CACHE_DIR=C:\ProgramData\MesaShaderCache` (`101` files, `~2.0 MB`). Both the disk cache and `ci55` feel unchanged in UI responsiveness, ruling out repeat shader compiles and a single flip slot as the main bottleneck.
- **Microsoft Store:** Installed for `kroesufos` (`Microsoft.WindowsStore 22611.1401.10.0`).
- **Internet sharing (live-verified):** USB NCM (`10.0.0.1` tablet <-> `10.0.0.2` Pixel 8) with NAT forwarding on tablet + Windows default route/DNS (`8.8.8.8`, `1.1.1.1`); `https://www.google.com` returns `200 OK`.
- **Internal UFS 3.1 bring-up (`ZumaUfs.sys`, `s9e` UEFI `11200cc`):**
  - Exposes `ACPI\ZUMAUFS0` (`Memory32Fixed 0x13200000, 0x2000`, `Extended Interrupt GSIV 498` = `SPI 466 + 32`); `s9c` is retained as the no-UFS gold backup.
  - Strictly read-only (all write/unmap/format/mode-select commands return `CHECK CONDITION / DATA PROTECT 0x07/0x27/0x00`) with non-destructive link adoption (never resets `HCE`, UniPro, PHY, or clocks).
  - Enumerates `OK / CM_PROB_NONE`, `Stage=3`, `HwReady=1`, `CAP=0x1383FF1F`, `VER=0x300`, `HCS=0x10F`, `HCE=1`, `InitAh8=0`, `InitUtrlBa=0xF8C4A000`, `InitNexus=0xFFFFFFFE`.
  - Fixed `IRQL_NOT_LESS_OR_EQUAL` BSOD (`PASSIVE_LEVEL` guard in `UfsRegSetDword`, `v11`), replaced `RtlZeroMemory`/`RtlCopyMemory` on uncached DMA memory with volatile helpers (`v19`), and fixed `MmAllocateContiguousMemorySpecifyCache(..., MmNonCached)` returning `NULL` (`v20` 16 KB block / 8 KB max transfer + `v21` `BoundAddr=0`) -> **`AllocMode=2` (`DmaPaLo=0xFD3BC000, DmaPaHi=0`)**.
  - `v22` verified **`DME_GET(PA_PWRMODE=0x1571)` returns `0x11` (`FAST_MODE`)**, `RbUtrlBa=0xFD3BC000`, and `RbUtrlRsr=1`, confirming the UniPro link is live and awake. However, zero-data `TUR` (`PrdtLength=0`) and `INQUIRY` both stall on doorbell (`Is=0, Dbr=1, Ocs=0xF, Resp=0`) for both `NEXUS` bit 0 = `0` (`0xFFFFFFFE`) and `1` (`0xFFFFFFFF`).
  - `v23` (`2256750`) attempted read-only inspection of `SYSREG_UFS` (`0x13020000`) and `VS_HCI 0x1170..0x118C`, triggering `WHEA_UNCORRECTABLE_ERROR` (ARM64 SError); **reverted in `48ede29`** back to safe `v22`.
- **Build toolchain:** `Mu-Silicium` UEFI (`shiba` RELEASE), `ZumaUfs.sys` (`build_zumaufs.yml`), `rk3588gpu.sys` (`build_zumamali_wddm.yml`), and Mesa D3D11 UMD (`build_zumamali_d3d11.yml`) build via GitHub Actions and/or locally on the tablet.

### Key Tensor G3 Workarounds

1. **USB Host (DWC3/xHCI):** Forces MAX77759 D+/D- switches and skips xHCI `HCRST`/BIOS ownership handoff so USB mass storage enumerates reliably in UEFI; Windows `usbxhci.sys` then drives `USB0` (`0x11210000`, GSIV `434`) natively.
2. **EL3 PSCI hang + MADT Parking Protocol:** Sets `FADT.ArmBootArch = 0` in `ZumaAcpiDxe.c` to prevent `smc #0` (`PSCI_VERSION` / `PSCI_MEM_PROTECT 0x84000013`) from hanging in Tensor G3 EL3, paired with `GICC.ParkingProtocolVersion = 1` + a zeroed `EfiReservedMemoryType` `ParkedAddress` page to satisfy `HalpInterruptParseMadt`.
3. **EL2 `MPAM2_EL2` trap (`winload.efi`):** Tensor G3 advertises `ID_AA64PFR0_EL1.MPAM = 1`, which causes `winload.efi`'s EL2 microvisor setup to touch `MPAM2_EL2`/`MPAMHCR_EL2` and stall in EL3. Patched at runtime (`MvBase + 0x8A8` -> `b +0x38`) inside `HookExitBootServices` after `ExitBootServices()` returns `EFI_SUCCESS`.
4. **Stale pre-kernel `SError` (`0xBE000011` -> BugCheck `0x124`):** One-shot EL2 consumer installed at `VBAR_EL2 + 0x580` with `HCR_EL2.AMO = 1` that consumes the pending pre-kernel `SError`, clears `HCR_EL2.AMO`, and `eret`s into `ntoskrnl.exe`.
5. **SVE `ZCR_EL1` trap (`ntoskrnl.exe + 0x50ED20`):** Patches `ubfx x8, x8, #32, #4` -> `mov x8, #0` to disable SVE detection in `KiSystemStartup`, and clears `CPTR_EL2.TZ` (bit 8).
6. **Touchscreen USI2/SPI20 master mode:** On Exynos USIv2, `USI_OPTION` (`0xC8`) bit 0 is `USIO_MASTER`; writing `0x03` (`USIO_MASTER | USI_HWACG_CLKREQ_ON`) keeps `CH_CFG` in master mode. The driver also enables S2MPG14 LDO4M/LDO25M via ACPM channel 2 when needed.
7. **CPU clock boost via ACPM:** `ZumaChipInfoDxe` sends 4-word `FREQ_REQ` packets on ACPM channel 0 (`cmd[0]=cal_id idx 2/3/4`, `cmd[1]=kHz`, `cmd[2]=0`, `cmd[3]=timestamp`) for CL0 `1704 MHz`, CL1 `2367 MHz`, CL2 `2914 MHz`.
8. **RAM map:** `MemoryMapLib.c` maps ACPM Mailbox/SRAM and exposes verified clean RAM regions (`High RAM` up to `0x9B2600000`, DTB reusable CMA regions `vscaler`/`faprev`/`vframe`/`vstream`, and clean low-bank System RAM slices) while avoiding pKVM and `nomap`/non-reusable reserved pools.

### Known Issues / Next Steps

- **`ZumaUfs` DMA stall (active investigation):** UniPro is confirmed in `FAST_MODE` (`DmePwrMode=0x11`), `MmNonCached` DMA succeeds (`AllocMode=2`, `DmaPaLo=0xFD3BC000`), and `UTRLBA`/`UTRLRSR` read back properly, yet the controller never completes slot 0 or updates `OCS` (`Is=0, Dbr=1, Ocs=0xF`). Primary remaining suspect is `S2MPU` / `SysMMU` DMA protection/routing on Tensor G3 (note `InitUtrlBa=0xF8C4A000` vs `DmaPaLo=0xFD3BC000`). Do not read `SYSREG_UFS` (`0x13020000`) or `VS_HCI 0x1170..0x118C` without confirming clock/TZ access (caused `WHEA_UNCORRECTABLE_ERROR` SError in `v23`).
- **`ZumaUfs` rollback pending:** DriverStore currently holds `v23`; boot `s9c` (no `UFS0`) once to replace it with `C:\ZumaUfs_v22\ZumaUfs.sys` (already on disk) before resuming on `s9e`.
- **GPU UI lag:** D3D10/11 + `pan_blend` disk caching and `MaxQueuedFlipOnVSync=2` (`ci55`) did not noticeably change UI responsiveness. Remaining candidates include linear scanout (no AFBC), lack of `NativeGpuFence`, and `MaxPlanes=1`. Avoid hot-restarting `ACPI\ZUMA0715\0` (`pnputil /restart-device` degrades the live GPU session until cold boot).
- **Touchscreen cold boot:** After a fresh UEFI boot when S2MPG14 LDO4M/LDO25M start OFF, `ZumaTouch` may need extended LDO settle delay / retry if `touch_addr == 0`.
- **x64/x86 Windows games:** Current Mesa Vulkan/D3D11/D3D12 UMDs are ARM64-only; x64/x86 games under Prism will need ARM64X/x64 UMD forwarders.
- **Power/PMIC/audio buttons:** No native drivers yet for power/volume buttons, battery charging control, or audio.

### Forward Roadmap

- Roll `ZumaUfs.sys` back to `v22` via `s9c`, then diagnose and resolve the UFS DMA completion stall (`S2MPU` / `SysMMU` / vendor HCI) to bring up read-only internal UFS 3.1.
- Revisit GPU performance (AFBC scanout, `NativeGpuFence`, multiplane overlay) after UFS bring-up.
- Build ARM64X/x64 UMDs for x64/x86 games under Prism.
- Native power/PMIC, audio, and thermal management work.

## Description

This Project focuses on Making ARM-Based Devices Boot Operating Systems like Windows or Linux using Custom UEFI Firmware.

## Resources

- [Status](Status.md)
- [Building](Building.md)
- [Guides](https://github.com/Project-Silicium/Guides/blob/main/README.md)
- [Discord Server](https://discord.gg/Dx2QgMx7Sv)

## Frequently asked Questions

### **Is my Device Supported in this Project?**
- To Check if your Device is Supported, Take a Look at the Status Page Referenced in the Section Above.

### **What do I do if my Device isn't Supported in this Project?**
- We made some Guides that Explain how to Port your Device that are Referenced in the Section Above.

## Credits

[Microsoft](https://github.com/microsoft/) for their [Project Mu](https://microsoft.github.io/mu/) which Powers this Project. <br>
[WOA-Project](https://github.com/WOA-Project/) for their [mu_andromeda_platforms](https://github.com/WOA-Project/mu_andromeda_platforms/) which is used as Base for this Project. <br>
[Project Aloha](https://github.com/Project-Aloha/) for their [mu_aloha_platforms](https://github.com/Project-Aloha/mu_aloha_platforms/) which is used as Reference for some SoCs. <br>
[Open Surface RT](https://openrt.gitbook.io/open-surfacert/) for their Help on Tegra Related Stuff.

[sonic011gamer](https://github.com/sonic011gamer/) and [halal-beef](https://github.com/halal-beef/) for their Amazing Work on Exynos Related Stuff.

## License

All code except drivers in `GPLDrivers` & `GPLApplications` & `GPLLibrary` directories are licensed under BSD-2-Clause. <br />
GPL Drivers are licensed under `GPLv2` or later license.
