# Xiaomi Mi MIX 3 (`perseus`) — iOS 16.7.16 (`20H392`) UniXNU Port

**English** | [简体中文](README.zh-CN.md)

A fully open-source repository with no closed-source binary blobs, running **iOS 16.7.16 (`20H392`, XNU `8796.141.3`)** on **Xiaomi Mi MIX 3 (`perseus`, Snapdragon 845 / SDM845 / Adreno 630 / PM8998)** via [UniXNU](https://github.com/UniXNU/UniXNU) and [Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) UEFI.

> **Copyright & DMCA Policy ([THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)):** No Apple IPSW / kernelcache / dyld binaries and no Qualcomm or Xiaomi proprietary GPU firmware or binary DTB blobs are distributed in this repository. Users must extract the required files locally from Apple's official CDN or their own device, then verify them against `upstream.lock.json`.

👉 **Full from-zero reproduction & build guide**: [**`docs/BUILD_FROM_ZERO.md`**](docs/BUILD_FROM_ZERO.md)

## Current Hardware-Verified Progress

| Subsystem | Source | Status & Notes |
| --- | --- | --- |
| **UEFI & Memory Map** | `external/uefi-perseus/`, `external/patches/uefi-perseus.patch` | **Verified on device** — boots UniXNU / DarwinBoot with physical GOP `1080×2340` (logical canvas `1125×2436 @3x`), unlocks **7.5 GiB usable RAM** (`0x1e0000000`), preserves stock TZ/PIL/Modem `no-map` regions |
| **XNU Kernel & 8-Core SMP** | `external/os-profiles/ios-16.7.16-20H392-unixnu/` | **Verified on device** — XNU `8796.141.3` (4K pages, prelinked kexts), full **8-core SMP + foreground userland big-core preference (`cpu4..7`)** while kernel driver threads stay on little cores `cpu0..3`; `watchdogd` stability fix |
| **CPU/GPU DVFS & Thermal** | `package/PerseusPMGR.cpp`, `native-smp-secondary.patch` | **Verified on device** — **20 Hz (50 ms) per-cluster load-based frequency scaling** across the full SDM845 OSM LUT (little `576–1766 MHz`, big `825–2803 MHz`), 300 ms touch boost, GPU idle scaling (`710 ↔ 257 MHz`), and `78°C / 72°C` thermal throttling |
| **GPU (Adreno 630 + Metal)** | `package/PerseusAdreno630.*`, `package/PerseusAdrenoClient.cpp`, `patches/mesa/` | **Verified on device** — Adreno 630 kernel driver (`0x06030001`: GMU/HFI/SMMU/ZAP/IRQ, 256 MiB BO cap) + Turnip Vulkan + `NativeAdrenoMetal.bundle`; hardware-accelerated rendering works in `backboardd`, `SpringBoard`, and apps |
| **Display & DPU Pipeline Flip** | `package/PerseusGopDisplay.cpp`, `unixnu-GopFramebuffer.patch` | **Verified on device** — GPU `scanout_opaque` scaling + **SDM845 DPU double-buffered hardware pipeline flip (`FB0`/`FB1`)** with zero latch timeouts; fixed stale-frame issue on screen blank; built-in status HUD (press `Vol+ & Vol-` together) |
| **UFS Storage & APFS/HFS+** | `package/PerseusUfs.cpp` | **Verified on device** — SDM845 UFS 3-window driver (`0–6G` OS, `6–10G` SystemOS union mount, `10–12G` read-write HFS+ Data mounted at `/private/var`) |
| **Touchscreen** | `package/PerseusTouch.cpp`, `package/PerseusTouchHID.cpp` | **Verified on device** — `TLMM_NORTH` GPIO bit-banged I2C (`31`=IRQ, `32`=RST, `33`=SDA, `34`=SCL) driving STMicroelectronics FTM5 (`@ 0x49`) / FocalTech (`@ 0x38`), adapted to the `20H392` `IOHIDDevice` ABI |
| **Physical Buttons** | `package/PerseusButtons.cpp` | **Verified on device** — read-only SPMI v5 observer (`0x0e600000`) polling PM8998 PON (Power, Vol-Down) + GPIO 6 (Vol-Up), mapped to iOS HID Consumer reports |

### Work in Progress

- Further GPU `scanout_opaque` shader optimization (FP32 FMA / vectorized memory access)
- Exposing the 32 hidden stock system apps (`/private/var/staged_system_apps`) and fixing Home Screen widgets (`bindfs_vget`)
- Smooth lock-screen fade-out animation and clean in-iOS shutdown (avoiding HFS+ `Data` corruption)
- Wireless connectivity and audio peripherals (Wi-Fi, Bluetooth, audio)

## Quick Start

1. Bootstrap pinned `UniXNU`, submodules, and `Mu-Silicium`, then apply all patches:
   ```bash
   git clone https://github.com/likeulike/perseus-ios16-port.git
   bash perseus-ios16-port/scripts/setup-workspace.sh .
   ```
2. Follow [`docs/BUILD_FROM_ZERO.md`](docs/BUILD_FROM_ZERO.md) to extract firmware and stock DTBs, fetch the `20H392` IPSW, build UEFI + XNU + `boot.img` + `userdata.simg`, flash `userdata` once, and boot via `fastboot boot` (or `tools/boot-perseus.ps1`).

## Repository Structure

- `upstream.lock.json`: Pinned commits for `UniXNU`, submodules, and `Mu-Silicium`, plus IPSW info and A630 firmware SHA-256 checksums.
- `package/`: Board kernel drivers (`PerseusTouch*`, `PerseusButtons`, `PerseusUfs`, `PerseusGopDisplay`, `PerseusPMGR`, `PerseusAdreno630*`, `PerseusAdrenoClient`).
- `patches/`, `configs/`, `dts/`, `board.toml`, `feeds.toml`: Mesa Turnip and XNU patches plus `perseus` board configuration.
- `scripts/`, `.github/workflows/build-gpu-plugin.yml`: Workspace setup, ABI/ADT/bootimg/userdata build scripts, and the GPU plugin CI workflow.
- `external/`, `tools/boot-perseus.ps1`: Companion patches for external repositories and the Windows Fastboot/ADB boot helper.
