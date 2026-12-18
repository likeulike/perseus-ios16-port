# 小米 MIX 3 (`perseus`) — iOS 16.7.16 (`20H392`) UniXNU 移植项目

[English](README.md) | **简体中文**

无任何闭源二进制文件的开源仓库，用于通过 [UniXNU](https://github.com/UniXNU/UniXNU) 和 [Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium) UEFI，在 **小米 MIX 3（`perseus`，骁龙 845 / SDM845 / Adreno 630 / PM8998）** 上运行 **iOS 16.7.16（`20H392`，XNU `8796.141.3`）**。

> **版权与 DMCA 声明（[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)）：** 本仓库不分发任何 Apple IPSW / kernelcache / dyld 二进制文件，也不包含任何高通或小米专有 GPU 固件或二进制 DTB。用户需从 Apple 官方 CDN 或自有设备本地提取并通过 `upstream.lock.json` 校验。

👉 **完整从零复现与构建教程**：[**`docs/BUILD_FROM_ZERO.md`**](docs/BUILD_FROM_ZERO.md)

## 当前实机已验证进展

| 子系统 | 源码位置 | 状态与说明 |
| --- | --- | --- |
| **UEFI 与内存映射** | `external/uefi-perseus/`, `external/patches/uefi-perseus.patch` | **实机已验证** — 引导 UniXNU / DarwinBoot，物理 GOP `1080×2340`（逻辑画布 `1125×2436 @3x`），已解锁 **7.5 GiB 可用内存**（`0x1e0000000`），保留原厂 TZ/PIL/Modem `no-map` 保留区 |
| **XNU 内核、8 核 SMP 与安全关机** | `external/os-profiles/ios-16.7.16-20H392-unixnu/` | **实机已验证** — XNU `8796.141.3`（4K 页、预链接 kext），**全 8 核 SMP + 用户态前台大核优先调度（`cpu4..7`）**（内核驱动留小核 `cpu0..3`）；修复 `watchdogd` 稳定性；**iOS 内正常安全关机**（`perseus-clean-shutdown.patch` + UFS 落盘刷写，杜绝损坏 HFS+ `Data`）；后台崩溃循环守护进程抑制（`.perseus-disabled-v5，保留 `duetexpertd``） |
| **系统自带应用与桌面小组件** | `perseus-early-mounts.patch`, `perseus-bindfs-widgets.patch`, `board.toml` | **实机已验证** — 已完整释放 `/private/var/staged_system_apps` 中的 **32+ 个系统自带应用**（`staged-apps=1`），并通过确定性 `bindfs` `fsid`/`vol-uuid` 与 `bindfs_vget` 实现**桌面小组件正常显示且重启持久保留** |
| **原生 iOS 16 壁纸与壁纸画廊** | `package/PerseusAdreno630.cpp`, `.github/workflows/build-gpu-plugin.yml`, `perseus-early-mounts.patch`, `patches/xnu/perseus-gpu-addon.patch` | **实机已验证** — **3D 天文壁纸（`AegirPoster`：地球、地球细节、月球、月球细节、太阳系，含锁屏景深效果）全部原生渲染正常**（为 `*Poster*` 放开 `supportsExtendedXR10Formats` 与 XR10 描述符提升）；**精选与收藏画廊**恢复（`duetexpertd`）；`PridePoster`、`WeatherPoster`、`EmojiPoster`、`GradientPoster`、条纹与光斑均原生渲染并支持重启持久保留 |
| **CPU/GPU 调频与温控** | `package/PerseusPMGR.cpp`, `package/PerseusAdreno630.cpp`, `native-smp-secondary.patch` | **实机已验证** — **20 Hz（50 ms）分簇真实负载调频**，覆盖 SDM845 OSM LUT 全档位（小核 `576–1766 MHz`、大核 `825–2803 MHz`）、300 ms 触摸升频、主线风格 **Adreno 630 DCVS**（3 窗口忙闲比 + 400 ms 空闲滞回，`710 ↔ 342/257 MHz`）及 `78°C / 72°C` 温控 |
| **GPU（Adreno 630 + Metal）** | `package/PerseusAdreno630.*`, `package/PerseusAdrenoClient.cpp`, `.github/workflows/build-gpu-plugin.yml`, `patches/mesa/` | **实机已验证** — Adreno 630 内核驱动（`0x06030001`，GMU/HFI/SMMU/ZAP/IRQ、`32 × 256 MiB` 客户端 IOVA 槽位与 `backboardd` 2 GiB 专槽、**批量 VM unmap + 单次 TLB 刷新**、无锁 BO 回收）+ Turnip Vulkan + `NativeAdrenoMetal.bundle`（MSAA resolve 渲染目标保护与 `mediaserverd` 屏蔽）；桌面、**控制中心**、**多任务切后台**与应用硬件加速渲染均已流畅运行 |
| **显示与 DPU 4.0 硬件缩放** | `package/PerseusGopDisplay.cpp`, `unixnu-GopFramebuffer.patch` | **实机已验证** — **SDM845 DPU 4.0 VIG0 QSEED3 v1.3 硬件缩放（`1125×2436 → 1080×2340`）** + TE 锁存双缓冲流水线翻页（`FB0`/`FB1`，`0x00C00000` 步幅），**7 帧锁屏平滑渐暗动画**，**息屏全帧纯黑清屏**（消除底部 Dock 残影），以及 **60 FPS 零闪烁内置诊断 HUD**（同时按 `音量+ & 音量-`，翻页锁存前直写后缓冲并支持实时抓取 `__DATA,__crash_info`） |
| **UFS 存储与 APFS/HFS+** | `package/PerseusUfs.cpp` | **实机已验证** — SDM845 UFS 三窗口驱动（`0–6G` OS、`6–10G` SystemOS 联合挂载、`10–12G` 可写 HFS+ Data 挂载于 `/private/var`），支持写缓存状态上报与关机同步刷盘 |
| **触摸屏** | `package/PerseusTouch.cpp`, `package/PerseusTouchHID.cpp` | **实机已验证** — `TLMM_NORTH` GPIO 模拟 I2C（`31`=IRQ、`32`=RST、`33`=SDA、`34`=SCL）驱动 STMicro FTM5（`@ 0x49`）/ FocalTech（`@ 0x38`），适配 20H392 `IOHIDDevice` ABI |
| **电池与充电管理** | `package/PerseusBattery.cpp`, `package/PerseusSpmi.h` | **实机已验证** — 苹果原生 **`AppleHDQGasGaugeControl : PerseusBattery : IOPMPowerSource`** + `AppleHDQGasGaugeControlUserClient`（4 KiB 共享环形缓冲区 + selector `2`/`3`/`8`），经共享带锁 SPMI v5 监听通道（`0x0e600000`）纯只读采集 **PMI8998（`SID 2`）FG Gen3**（`0x240`/`0x241`：真实电量 SOC、电压 `VBATT`、带符号电流 `IBATT`、11 位温度 `BATT_TEMP`）与 **SMB2**（`0x210`/`0x213`/`0x214`/`0x216`：USB 有线与 Qi 无线 DC 接入、APSD/ICL）；200 ms 插拔快检（拔线 ~0.3–0.4 秒响应，小米原装充电器与电脑 USB-A 均零闪烁）并在 HUD 显示实时 `BAT:` 遥测 |
| **实体按键** | `package/PerseusButtons.cpp`, `package/PerseusSpmi.h` | **实机已验证** — 共享 `IOLock` 保护的只读 SPMI v5 监听（`0x0e600000`）轮询 PM8998 PON（电源、音量下）+ GPIO 6（音量上），映射为 iOS HID Consumer 报告 |

### 正在推进中的工作

- 电池健康标定信息（「设置 → 电池健康与充电」最大容量显示）
- 含 HEIC 资源的收藏壁纸卡片（`7400.WWDC_2022` / `7420.Clownfish`）
- DPU 零拷贝直出（`dpu-scanout=2`）与硬件 VBlank 中断
- 精简 `kernel_args` 启动参数余量（`BOOT_LINE_LENGTH = 608`）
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
- `package/`：板级内核驱动（`PerseusTouch*`、`PerseusButtons`、`PerseusBattery`、`PerseusSpmi.h`、`PerseusUfs`、`PerseusGopDisplay`、`PerseusPMGR`、`PerseusAdreno630*`、`PerseusAdrenoClient`）。
- `patches/`、`configs/`、`dts/`、`board.toml`、`feeds.toml`：Mesa Turnip 与 XNU 补丁及 `perseus` 板级配置。
- `scripts/`、`.github/workflows/build-gpu-plugin.yml`：工作区初始化、ABI/ADT/bootimg/userdata 构建脚本与 GPU 插件 CI 工作流。
- `external/`、`tools/boot-perseus.ps1`：外部仓库配套补丁与 Windows Fastboot/ADB 引导辅助脚本。

