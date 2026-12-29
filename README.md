# Project Silicium UEFI for ARM64-Based Devices

<!-- ![Banner](https://github.com/Project-Silicium/Mu-Silicium/blob/main/Resources/Pictures/Banner.png) -->

## Google Pixel 8 (`shiba` / Tensor G3 `zuma`) Bring-Up

Target: **Google Pixel 8 (`shiba`, Tensor G3 `zuma`)** booting **native Windows 11 24H2 ARM64** via non-destructive RAM boot (`fastboot boot Mu-shiba.img`). No flashing or repartitioning is required.

### Current Progress

| Stage | Milestone | Status |
| :--- | :--- | :--- |
| 1 | Minimal `shiba` UEFI / BDS console & framebuffer | Done |
| 2 | DWC3/xHCI USB Host mode (480 Mbps High-Speed) + bulk SCSI transfers | Done |
| 3–4 | Minimal Zuma ACPI tables + Win11 24H2 ESP/`boot.wim` + `BOOTAA64.EFI` | Done |
| 5 | `winload.efi` post-`ExitBootServices()` handoff into `ntoskrnl.exe` | Done |
| 6 | `ntoskrnl.exe` Phase 0/1, `HalInitSystem` (GICv3 + Generic Timer), Windows 11 spinning boot ring live on hardware | In progress (Stage 6w: diagnosing `0x1D5 DRIVER_PNP_WATCHDOG`) |
| 7 | Cleanup debug bars/hex/probes & temp 30s watchdog patch, retain permanent Tensor G3 fixes | Planned |
| 8 | Re-enable `USB0` (HID/storage/KDNET), SMP (9 Tensor G3 cores + `PPTT` + safe PSCI), UFS/touchscreen/power | Planned |

**Latest verified hardware milestone:** Native Windows 11 24H2 ARM64 `ntoskrnl.exe`, GICv3, Generic Timer, `acpi.sys`, `BasicDisplay`, and the **spinning boot ring** all run live on the Pixel 8. Currently diagnosing a `0x1D5` (`DRIVER_PNP_WATCHDOG`) stall in `PnpDeviceActionThread` (`WatchdogType = 2`, `DevNode = 0xFFFFD486C5805BB0`, `DevObj = 0xFFFFD486C5802E10`). Stage 6w is built and ready to dump the exact hung `InstancePath` and `DriverName`.

### Key Tensor G3 Workarounds

1. **USB Host (DWC3/xHCI):** Forces MAX77759 D+/D- switches and skips xHCI `HCRST`/BIOS ownership handoff so USB mass storage enumerates reliably at High-Speed.
2. **EL3 PSCI hang + MADT Parking Protocol:** Sets `FADT.ArmBootArch = 0` in `ZumaAcpiDxe.c` to prevent `smc #0` (`PSCI_VERSION` / `PSCI_MEM_PROTECT 0x84000013`) from hanging in Tensor G3 EL3, paired with `GICC.ParkingProtocolVersion = 1` + a zeroed `EfiReservedMemoryType` `ParkedAddress` page to satisfy `HalpInterruptParseMadt` (avoiding `0x5C / 0x200 / 0xC000000D`).
3. **EL2 `MPAM2_EL2` trap (`winload.efi`):** Tensor G3 advertises `ID_AA64PFR0_EL1.MPAM = 1`, which causes `winload.efi`'s EL2 microvisor setup to touch `MPAM2_EL2`/`MPAMHCR_EL2` and stall in EL3. Patched at runtime (`MvBase + 0x8A8` → `b +0x38`) inside `HookExitBootServices` after `ExitBootServices()` returns `EFI_SUCCESS`.
4. **Stale pre-kernel `SError` (`0xBE000011` → BugCheck `0x124`):** One-shot EL2 consumer installed at `VBAR_EL2 + 0x580` with `HCR_EL2.AMO = 1` that consumes the pending pre-kernel `SError`, clears `HCR_EL2.AMO`, and `eret`s into `ntoskrnl.exe`.
5. **SVE `ZCR_EL1` trap (`ntoskrnl.exe + 0x50ED20`):** Patches `ubfx x8, x8, #32, #4` → `mov x8, #0` to disable SVE detection in `KiSystemStartup` → `0xA60DC8` → `0x50ED00`, and clears `CPTR_EL2.TZ` (bit 8).

### Forward Roadmap (Stages 6w → 8)

- **Stage 6w–6z:** Decode the hung `DevNode`/`DriverName` for `0x1D5`, resolve the PnP stall, and reach the WinPE / Windows Setup GUI.
- **Stage 7:** Remove temporary debug bars, hex dumps, halt probes, and the 30s PnP watchdog patch while keeping the permanent Tensor G3 fixes (`FADT.ArmBootArch = 0`, MADT parking page, `MPAM2_EL2` bypass, one-shot `SError` consumer, SVE `ZCR_EL1` bypass).
- **Stage 8:** Re-enable `USB0` (DWC3 xHCI) in Windows for HID/storage/KDNET, bring up SMP (all 9 Tensor G3 cores with `PPTT` and safe PSCI handling), and work toward UFS, touchscreen, and power drivers.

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
- We made some Guides that Explain How to Port your Device that are Referenced in the Section Above.

## Credits

[Microsoft](https://github.com/microsoft/) for their [Project Mu](https://microsoft.github.io/mu/) which Powers this Project. <br>
[WOA-Project](https://github.com/WOA-Project/) for their [mu_andromeda_platforms](https://github.com/WOA-Project/mu_andromeda_platforms/) which is used as Base for this Project. <br>
[Project Aloha](https://github.com/Project-Aloha/) for their [mu_aloha_platforms](https://github.com/Project-Aloha/mu_aloha_platforms/) which is used as Reference for some SoCs. <br>
[Open Surface RT](https://openrt.gitbook.io/open-surfacert/) for their Help on Tegra Related Stuff.

[sonic011gamer](https://github.com/sonic011gamer/) and [halal-beef](https://github.com/halal-beef/) for their Amazing Work on Exynos Related Stuff.

## License

All code except drivers in `GPLDrivers` & `GPLApplications` & `GPLLibrary` directories are licensed under BSD-2-Clause. <br />
GPL Drivers are licensed under `GPLv2` or later license.
