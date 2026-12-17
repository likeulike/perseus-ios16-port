# 小米 MIX 3 (`perseus`) — iOS 16.7.16 (`20H392`) UniXNU 移植项目

[English](README.md) | **简体中文**

无任何闭源二进制文件的开源仓库，用于通过 [UniXNU](https://github.com/UniXNU/UniXNU) 和 [Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) UEFI，在 **小米 MIX 3（`perseus`，骁龙 845 / SDM845 / Adreno 630 / PM8998）** 上运行 **iOS 16.7.16（`20H392`，XNU `8796.141.3`）**。

> **版权与 DMCA 声明（[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)）：** 本仓库不分发任何 Apple IPSW / kernelcache / dyld 二进制文件，也不包含任何高通或小米专有 GPU 固件或二进制 DTB。用户需从 Apple 官方 CDN 或自有设备本地提取并通过 `upstream.lock.json` 校验。

👉 **完整从零复现与构建教程**：[**`docs/BUILD_FROM_ZERO.md`**](docs/BUILD_FROM_ZERO.md)

## 当前实机已验证进展

| 子系统 | 源码位置 | 状态与说明 |
| --- | --- | --- |
| **UEFI 与内存映射** | `external/uefi-perseus/`, `external/patches/uefi-perseus.patch` | **实机已验证** — 引导 UniXNU / DarwinBoot，物理 GOP `1080×2340`（逻辑画布 `1125×2436 @3x`），已解锁 **7.5 GiB 可用内存**（`0x1e0000000`），保留原厂 TZ/PIL/Modem `no-map` 保留区 |
| **XNU 内核与 8 核 SMP** | `external/os-profiles/ios-16.7.16-20H392-unixnu/` | **实机已验证** — XNU `8796.141.3`（4K 页、预链接 kext），**全 8 核 SMP + 用户态前台大核优先调度（`cpu4..7`）**（内核驱动留小核 `cpu0..3`），修复 `watchdogd` 稳定性问题 |
| **CPU/GPU 调频与温控** | `package/PerseusPMGR.cpp`, `native-smp-secondary.patch` | **实机已验证** — **20 Hz（50 ms）分簇负载调频**，覆盖 SDM845 OSM LUT 全档位（小核 `576–1766 MHz`、大核 `825–2803 MHz`）、300 ms 触摸升频、GPU 空闲降频（`710 ↔ 257 MHz`）及 `78°C / 72°C` 温控 |
| **GPU（Adreno 630 + Metal）** | `package/PerseusAdreno630.*`, `package/PerseusAdrenoClient.cpp`, `patches/mesa/` | **实机已验证** — Adreno 630 内核驱动（`0x06030001`，GMU/HFI/SMMU/ZAP/IRQ、256 MiB BO 上限）+ Turnip Vulkan + `NativeAdrenoMetal.bundle`，已实现 `backboardd`、`SpringBoard` 及应用硬件加速渲染 |
| **显示与 DPU 流水线翻页** | `package/PerseusGopDisplay.cpp`, `unixnu-GopFramebuffer.patch` | **实机已验证** — GPU `scanout_opaque` 缩放 + **SDM845 DPU 双缓冲硬件流水线翻页（`FB0`/`FB1`）**，零锁存超时；修复息屏卡旧帧问题；内置状态 HUD（同时按 `音量+ & 音量-`） |
| **UFS 存储与 APFS/HFS+** | `package/PerseusUfs.cpp` | **实机已验证** — SDM845 UFS 三窗口驱动（`0–6G` OS、`6–10G` SystemOS 联合挂载、`10–12G` 可写 HFS+ Data 挂载于 `/private/var`） |
| **触摸屏** | `package/PerseusTouch.cpp`, `package/PerseusTouchHID.cpp` | **实机已验证** — `TLMM_NORTH` GPIO 模拟 I2C（`31`=IRQ、`32`=RST、`33`=SDA、`34`=SCL）驱动 STMicro FTM5（`@ 0x49`）/ FocalTech（`@ 0x38`），适配 20H392 `IOHIDDevice` ABI |
| **实体按键** | `package/PerseusButtons.cpp` | **实机已验证** — 只读 SPMI v5 监听（`0x0e600000`）轮询 PM8998 PON（电源、音量下）+ GPIO 6（音量上），映射为 iOS HID Consumer 报告 |

### 正在推进中的工作
- `scanout_opaque` GPU 合成着色器进一步优化（FP32 FMA / 向量化访存）
- 释放被遮盖的 32 个系统自带应用（`/private/var/staged_system_apps`）并修复桌面小组件（`bindfs_vget`）
- 锁屏平滑渐暗动画与 iOS 内正常安全关机（杜绝损坏 HFS+ `Data` 分区）
- 无线连接与音频等外设支持（Wi-Fi、蓝牙、音频）

## 快速开始

1. 初始化锁定版本的 `UniXNU`、子模块、`Mu-Silicium` 并应用全部补丁：
   ```bash
   git clone https://github.com/likeulike/perseus-ios16-port.git
   bash perseus-ios16-port/scripts/setup-workspace.sh .
   ```
2. 按 [`docs/BUILD_FROM_ZERO.md`](docs/BUILD_FROM_ZERO.md) 提取固件与原厂 DTB、拉取 `20H392` IPSW、编译 UEFI + XNU + `boot.img` + `userdata.simg`，刷入一次 `userdata` 后通过 `fastboot boot`（或 `tools/boot-perseus.ps1`）引导开机。

## 仓库目录结构

- `upstream.lock.json`：`UniXNU`、子模块与 `Mu-Silicium` 的提交锁定信息、IPSW 信息与 A630 固件 SHA-256 校验值。
- `package/`：板级内核驱动（`PerseusTouch*`、`PerseusButtons`、`PerseusUfs`、`PerseusGopDisplay`、`PerseusPMGR`、`PerseusAdreno630*`、`PerseusAdrenoClient`）。
- `patches/`、`configs/`、`dts/`、`board.toml`、`feeds.toml`：Mesa Turnip 与 XNU 补丁及 `perseus` 板级配置。
- `scripts/`、`.github/workflows/build-gpu-plugin.yml`：工作区初始化、ABI/ADT/bootimg/userdata 构建脚本与 GPU 插件 CI 工作流。
- `external/`、`tools/boot-perseus.ps1`：外部仓库配套补丁与 Windows Fastboot/ADB 引导辅助脚本。
