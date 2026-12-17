# Xiaomi Mi MIX 3 (`perseus`) — iOS 16.7.16 (`20H392`) UniXNU Port

Complete, binary-free open-source repository for running **iOS 16.7.16 (`20H392`, XNU `8796.141.3`)** on **Xiaomi Mi MIX 3 (`perseus`, Snapdragon 845 / SDM845 / Adreno 630 / PM8998)** via [UniXNU](https://github.com/UniXNU/UniXNU) and [Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) UEFI.

> **Copyright & DMCA Policy ([THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)):** No Apple IPSW/kernelcache/dyld binaries and no Qualcomm/Xiaomi proprietary GPU firmware or binary DTB blobs are distributed in this repository. All required vendor/Apple files are fetched or extracted locally by the user from Apple CDN and their own device, then verified against `upstream.lock.json`.

👉 **完整从零复现与构建教程**：[**`docs/BUILD_FROM_ZERO.md`**](docs/BUILD_FROM_ZERO.md)

## Current Verified Status

| Subsystem | Source | Status & Notes |
| --- | --- | --- |
| **UEFI & DarwinBoot** | `external/uefi-perseus/`, `external/patches/uefi-perseus.patch`, `external/patches/unixnu-DarwinBoot.patch` | **Working** — boots into UniXNU / DarwinBoot with 1080x2340 GOP framebuffer |
| **XNU Kernel & iOS 16 Profile** | `external/os-profiles/ios-16.7.16-20H392-unixnu/`, `external/patches/unixnu-core.patch` | **Working** — XNU `8796.141.3` with 4K page patches, prelinked kexts (`emit_prelink.py`), and early `/private/var` skeleton seeder |
| **UFS Storage & APFS/HFS** | `package/PerseusUfs.cpp`, `package/PerseusPMGR.cpp` | **Working** — SDM845 UFS 3-window driver (`0-6G` OS, `6-10G` SystemOS, `10-12G` RW Data) |
| **Display (`IOFramebuffer`)** | `package/PerseusGopDisplay.cpp`, `external/patches/unixnu-GopFramebuffer.patch` | **Working (CPU fallback)** — iOS 16 userland UI works cleanly with `--no-gpu` |
| **Touchscreen** | `package/PerseusTouch.cpp`, `package/PerseusTouchHID.cpp` | **Verified on device** — SDM845 `TLMM_NORTH` GPIOs (`31`=IRQ, `32`=RST, `33`=SDA, `34`=SCL bit-bang I2C) driving STMicroelectronics FTM5 (`st,fts @ 0x49`) / FocalTech (`@ 0x38`) and 20H392 `IOHIDDevice` ABI |
| **Physical Buttons** | `package/PerseusButtons.cpp` | **Verified on device** — read-only SDM845 SPMI v5 observer (`0x0e600000`) polling PM8998 PON (`kpdpwr` Power bit 0, `resin` Vol-Down bit 1) and GPIO 6 (`key_vol_up`), mapped to HID Consumer report ID 3 |
| **GPU (Adreno 630 + Metal)** | `package/PerseusAdreno630.*`, `package/PerseusAdrenoClient.cpp`, `patches/mesa/`, `.github/workflows/build-gpu-plugin.yml` | **Hardware/KMD bring-up working; Metal WIP** — GMU boot, HFI handshake, SMMU, ZAP, IRQ & `cp-selftest` pass (`live A630 0x06030001`). Turnip + `NativeAdrenoMetal.bundle` connect from `mediaserverd`/`backboardd`; latest WC BO, cache invalidation, and iOS 16 `NBFunction`/`NBLibrary` SPI fixes are included |

## Quick Start (Zero-to-Boot)

1. Bootstrap pinned `UniXNU`, submodules, `Mu-Silicium`, and apply all patches:
   ```bash
   git clone https://github.com/likeulike/perseus-ios16-port.git
   bash perseus-ios16-port/scripts/setup-workspace.sh .
   ```
2. Follow [`docs/BUILD_FROM_ZERO.md`](docs/BUILD_FROM_ZERO.md) to:
   - Extract your own MIX 3 `/vendor/firmware/a630_*` and stock `boot_dtb_1.dtb`
   - Fetch Apple's official `20H392` IPSW via `unixnu fetch`
   - Build UEFI + XNU kernel + `boot.img` + 3-window `userdata.simg`
   - Flash `userdata` once and boot with `fastboot boot` (or `tools/boot-perseus.ps1`).

## Repository Structure

- `upstream.lock.json`: Exact pinned commits for `UniXNU`, submodules, and `Mu-Silicium`, plus Apple CDN IPSW info and Qualcomm A630 firmware SHA-256 verification checksums.
- `package/`: Board drivers for Touch (`PerseusTouch.cpp`, `PerseusTouchHID.cpp`), Buttons (`PerseusButtons.cpp`), UFS (`PerseusUfs.cpp`), Display (`PerseusGopDisplay.cpp`), PMGR (`PerseusPMGR.cpp`), and Adreno 630 GPU/KMD (`PerseusAdreno630.*`, `PerseusAdrenoClient.cpp`).
- `patches/`: Turnip A630 Mesa patch (`turnip-a6xx-emulate-8bit-16bit-ssbo.patch`) and XNU `perseus` patches.
- `configs/`, `dts/`, `board.toml`, `feeds.toml`: `perseus` board configuration and defconfigs.
- `scripts/`: Workspace bootstrap (`setup-workspace.sh`), kernel ABI binding (`build-perseus-pmgr.py`), firmware header generator (`gen-a630-fw-header.py`), ADT helper (`make-perseus-adt.py`), boot image packer (`build-gpu-bootimg.py`), and 3-window sparse userdata builder (`build-userdata-image.py`).
- `.github/workflows/build-gpu-plugin.yml`: GitHub Actions workflow building `libvulkan_freedreno.dylib` (Turnip) and `NativeAdrenoMetal.bundle` for iOS 16.7.
- `external/`: Companion changes outside `UniXNU-perseus` (`UniXNU-sdm845-common/`, `os-profiles/ios-16.7.16-20H392-unixnu/`, `uefi-perseus/`, and `patches/*.patch`).
- `tools/boot-perseus.ps1`: Windows PowerShell helper that watches for Fastboot or ADB/TWRP recovery and boots the generated `boot.img` automatically.
