# Xiaomi Mi MIX 3 (`perseus`) — iOS 16.7.16 (`20H392`) UniXNU Port

**English** | [简体中文](README.zh-CN.md)

A fully open-source repository with no closed-source binary blobs, running **iOS 16.7.16 (`20H392`, XNU `8796.141.3`)** on **Xiaomi Mi MIX 3 (`perseus`, Snapdragon 845 / SDM845 / Adreno 630 / PM8998)** via [UniXNU](https://github.com/UniXNU/UniXNU) and [Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) UEFI.

> **Copyright & DMCA Policy ([THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)):** No Apple IPSW / kernelcache / dyld binaries and no Qualcomm or Xiaomi proprietary GPU firmware or binary DTB blobs are distributed in this repository. Users must extract the required files locally from Apple's official CDN or their own device, then verify them against `upstream.lock.json`.

👉 **Full from-zero reproduction & build guide**: [**`docs/BUILD_FROM_ZERO.md`**](docs/BUILD_FROM_ZERO.md)

## Current Hardware-Verified Progress

| Subsystem | Source | Status & Notes |
| --- | --- | --- |
| **UEFI & Memory Map** | `external/uefi-perseus/`, `external/patches/uefi-perseus.patch` | **Verified on device** — boots UniXNU / DarwinBoot with physical GOP `1080×2340` (logical canvas `1125×2436 @3x`), unlocks **7.5 GiB usable RAM** (`0x1e0000000`), preserves stock TZ/PIL/Modem `no-map` regions |
| **XNU Kernel, 8-Core SMP & Clean Shutdown** | `external/os-profiles/ios-16.7.16-20H392-unixnu/` | **Verified on device** — XNU `8796.141.3` (4K pages, prelinked kexts), full **8-core SMP + foreground userland big-core preference (`cpu4..7`)** while kernel drivers stay on little cores (`cpu0..3`); `watchdogd` stability fix; **clean in-iOS shutdown** (`perseus-clean-shutdown.patch` + UFS flush) preventing HFS+ `Data` corruption; crash-looping daemon suppression (`.perseus-disabled-v5, `duetexpertd` enabled`) |
| **Stock System Apps & Widgets** | `perseus-early-mounts.patch`, `perseus-bindfs-widgets.patch`, `board.toml` | **Verified on device** — **32+ stock iOS system apps** exposed from `/private/var/staged_system_apps` (`staged-apps=1`) and **Home Screen widgets** working and persisting across reboots via deterministic `bindfs` `fsid`/`vol-uuid` and `bindfs_vget` |
| **Native iOS 16 Wallpapers & Gallery** | `package/PerseusAdreno630.cpp`, `.github/workflows/build-gpu-plugin.yml`, `perseus-early-mounts.patch`, `patches/xnu/perseus-gpu-addon.patch` | **Verified on device** — **3D Astronomy wallpapers (`AegirPoster`: Earth, Earth Detail, Moon, Moon Detail, Solar System with depth effect)** fixed via `*Poster*` `supportsExtendedXR10Formats` & XR10 descriptor promotion; **Featured & Collections gallery** restored (`duetexpertd`); `PridePoster`, `WeatherPoster`, `EmojiPoster`, `GradientPoster`, `Stripe`, and `Bokeh` render natively and persist across reboots |
| **CPU/GPU DVFS & Thermal** | `package/PerseusPMGR.cpp`, `package/PerseusAdreno630.cpp`, `native-smp-secondary.patch` | **Verified on device** — **20 Hz (50 ms) per-cluster real-load frequency scaling** across the full SDM845 OSM LUT (little `576–1766 MHz`, big `825–2803 MHz`), 300 ms touch boost, mainline-style **Adreno 630 DCVS** (3-window busy ratio + 400 ms idle hysteresis, `710 ↔ 342/257 MHz`), and `78°C / 72°C` thermal throttling |
| **GPU (Adreno 630 + Metal)** | `package/PerseusAdreno630.*`, `package/PerseusAdrenoClient.cpp`, `.github/workflows/build-gpu-plugin.yml`, `patches/mesa/` | **Verified on device** — Adreno 630 KMD (`0x06030001`: GMU/HFI/SMMU/ZAP/IRQ, 32 × 256 MiB client IOVA slots (2 GiB Slot 0 for `backboardd`), **batched VM unmap + single TLB invalidate**, lock-free BO retirement) + Turnip Vulkan + `NativeAdrenoMetal.bundle` (MSAA resolve render-target guard & `mediaserverd` exclusion); smooth hardware-accelerated rendering across Home Screen, **Control Center**, **App Switcher**, and apps |
| **Display & DPU 4.0 Hardware Scaling** | `package/PerseusGopDisplay.cpp`, `unixnu-GopFramebuffer.patch` | **Verified on device** — **SDM845 DPU 4.0 VIG0 QSEED3 v1.3 hardware scaling (`1125×2436 → 1080×2340`)** + TE-latched double-buffered pipeline flip (`FB0`/`FB1`, `0x00C00000` slot stride), **smooth 7-frame lock-screen fade-out**, **full-frame pure-black screen-off blanking** (zero bottom Dock ghosting), and **60 FPS zero-flicker diagnostic HUD** (`Vol+ & Vol-`, blitted pre-latch with live `__DATA,__crash_info` capture) |
| **UFS Storage & APFS/HFS+** | `package/PerseusUfs.cpp` | **Verified on device** — SDM845 UFS 3-window driver (`0–6G` OS, `6–10G` SystemOS union mount, `10–12G` read-write HFS+ Data mounted at `/private/var`) with write-cache state reporting and synchronous shutdown flush |
| **Touchscreen** | `package/PerseusTouch.cpp`, `package/PerseusTouchHID.cpp` | **Verified on device** — `TLMM_NORTH` GPIO bit-banged I2C (`31`=IRQ, `32`=RST, `33`=SDA, `34`=SCL) driving STMicroelectronics FTM5 (`@ 0x49`) / FocalTech (`@ 0x38`), adapted to the `20H392` `IOHIDDevice` ABI |
| **Battery & Charging** | `package/PerseusBattery.cpp`, `package/PerseusSpmi.h` | **Verified on device** — native **`AppleHDQGasGaugeControl : PerseusBattery : IOPMPowerSource`** + `AppleHDQGasGaugeControlUserClient` (4 KiB shared ring + selectors `2`/`3`/`8`), reading **PMI8998 (`SID 2`) FG Gen3** (`0x240`/`0x241`: real SOC, `VBATT`, signed `IBATT`, 11-bit `BATT_TEMP`) and **SMB2** (`0x210`/`0x213`/`0x214`/`0x216`: wired USB + Qi wireless DC, APSD/ICL) over shared `IOLock`-protected SPMI v5 observer (`0x0e600000`); 200 ms fast plug/unplug detection (~0.3–0.4 s unplug, zero-flicker across Xiaomi charger & PC USB-A) and live HUD `BAT:` telemetry |
| **Physical Buttons** | `package/PerseusButtons.cpp`, `package/PerseusSpmi.h` | **Verified on device** — shared `IOLock`-protected read-only SPMI v5 observer (`0x0e600000`) polling PM8998 PON (Power, Vol-Down) + GPIO 6 (Vol-Up), mapped to iOS HID Consumer reports |

### Work in Progress

- Battery Health calibration profile (`Maximum Capacity` in Settings → Battery Health)
- HEIC-backed Collections cards (`7400.WWDC_2022` / `7420.Clownfish`)
- DPU zero-copy scanout (`dpu-scanout=2`) and hardware VBlank IRQ
- Trimming `kernel_args` headroom (`BOOT_LINE_LENGTH = 608`)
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
- `package/`: Board kernel drivers (`PerseusTouch*`, `PerseusButtons`, `PerseusBattery`, `PerseusSpmi.h`, `PerseusUfs`, `PerseusGopDisplay`, `PerseusPMGR`, `PerseusAdreno630*`, `PerseusAdrenoClient`).
- `patches/`, `configs/`, `dts/`, `board.toml`, `feeds.toml`: Mesa Turnip and XNU patches plus `perseus` board configuration.
- `scripts/`, `.github/workflows/build-gpu-plugin.yml`: Workspace setup, ABI/ADT/bootimg/userdata build scripts, and the GPU plugin CI workflow.
- `external/`, `tools/boot-perseus.ps1`: Companion patches for external repositories and the Windows Fastboot/ADB boot helper.

