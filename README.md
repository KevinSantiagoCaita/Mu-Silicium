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
| 6 | `ntoskrnl.exe` Phase 0/1, `HalInitSystem` (GICv3 + Generic Timer), Windows 11 24H2 ARM64 WinRE/WinPE GUI + Command Prompt + native `usbxhci.sys` USB Host | Done |
| 7 | Cleanup debug bars/hex/hooks, retain permanent Tensor G3 fixes | Done (Stage 7c: gated behind `ZUMA_DEBUG_BARS`) |
| 8 | SMP (9 Tensor G3 cores + `PPTT` + safe PSCI), full Windows 11 Setup / desktop / VHDX, native UFS / touchscreen / power drivers | Planned |

**Latest verified hardware milestone (Stage 7b):** Native **Windows 11 24H2 ARM64 WinRE/WinPE** boots to the "Choose your keyboard layout" → "Choose an option" → **Command Prompt** GUI on the Pixel 8, with **native Windows `usbxhci.sys` USB Host working out of the box** (verified with an external USB-A-to-C mouse).

### Key Tensor G3 Workarounds

1. **USB Host (DWC3/xHCI):** Forces MAX77759 D+/D- switches and skips xHCI `HCRST`/BIOS ownership handoff so USB mass storage enumerates reliably at High-Speed in UEFI; Windows `usbxhci.sys` then drives `USB0` (`0x11210000`, GSIV `434`) natively.
2. **EL3 PSCI hang + MADT Parking Protocol:** Sets `FADT.ArmBootArch = 0` in `ZumaAcpiDxe.c` to prevent `smc #0` (`PSCI_VERSION` / `PSCI_MEM_PROTECT 0x84000013`) from hanging in Tensor G3 EL3, paired with `GICC.ParkingProtocolVersion = 1` + a zeroed `EfiReservedMemoryType` `ParkedAddress` page to satisfy `HalpInterruptParseMadt` (avoiding `0x5C / 0x200 / 0xC000000D`).
3. **EL2 `MPAM2_EL2` trap (`winload.efi`):** Tensor G3 advertises `ID_AA64PFR0_EL1.MPAM = 1`, which causes `winload.efi`'s EL2 microvisor setup to touch `MPAM2_EL2`/`MPAMHCR_EL2` and stall in EL3. Patched at runtime (`MvBase + 0x8A8` → `b +0x38`) inside `HookExitBootServices` after `ExitBootServices()` returns `EFI_SUCCESS`.
4. **Stale pre-kernel `SError` (`0xBE000011` → BugCheck `0x124`):** One-shot EL2 consumer installed at `VBAR_EL2 + 0x580` with `HCR_EL2.AMO = 1` that consumes the pending pre-kernel `SError`, clears `HCR_EL2.AMO`, and `eret`s into `ntoskrnl.exe`.
5. **SVE `ZCR_EL1` trap (`ntoskrnl.exe + 0x50ED20`):** Patches `ubfx x8, x8, #32, #4` → `mov x8, #0` to disable SVE detection in `KiSystemStartup` → `0xA60DC8` → `0x50ED00`, and clears `CPTR_EL2.TZ` (bit 8).

### Forward Roadmap (Stage 8)

- **SMP (multi-core):** Expand `ZUMA_CORE_COUNT` from `1` to all `9` Tensor G3 cores with `PPTT` and safe PSCI handling.
- **Full Windows 11:** Boot Windows Setup (index 2) or a pre-installed Windows 11 ARM64 VHDX over USB.
- **Native drivers:** UFS, touchscreen, power/PMIC, and GPU/display.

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
