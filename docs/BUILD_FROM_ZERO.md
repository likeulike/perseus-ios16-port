# 从零开始编译与运行 Guide (Xiaomi Mi MIX 3 / `perseus` + iOS 16.7.16 `20H392`)

本指南说明如何在**不分发任何 Apple 或 Qualcomm 专有二进制**的前提下，由使用者在自己的电脑上从零拉取开源上游、提取本机固件与官方 IPSW，完成全部编译并在小米 MIX 3（`perseus`）上启动 iOS 16.7.16。

---

## 0. 法律与版权边界（为什么仓库内不含固件/镜像）
- 仓库内 **不包含** Apple IPSW、`kernelcache`、`dyld`、TrustCache，也不包含 Qualcomm/小米的 `a630_gmu.bin`、`a630_sqe.fw`、`a630_zap.*` 或原厂 `.dtb`。
- 这些文件全部在构建时由你在本地从 **Apple 官方 CDN** 和 **你自己的 MIX 3 手机** 提取生成。

---

## 1. 环境准备

### Linux（推荐 Ubuntu 24.04 / WSL2，编译 UEFI 与 XNU 内核）
安装基本依赖与工具：
```bash
sudo apt update
sudo apt install -y git python3 python3-pip clang lld llvm make cmake ninja-build \
  device-tree-compiler hfsprogs p7zip-full curl rsync
```
安装 Android `fastboot` / `adb`（Windows 或 Linux 均可），以及 Python 提取工具（如 `extract-dtb`）：
```bash
pip3 install extract-dtb
```

### 可选：macOS 或 GitHub Actions（仅当开启 GPU Metal 插件时）
- 若只先验证 **UEFI + XNU + UFS + CPU 屏幕显示 + 触摸 + 按键（稳定可进桌面操作）**，**不需要 macOS**，Linux 即可完成全部构建。
- 若同时构建 Adreno 630 Metal 用户态插件（`NativeAdrenoMetal.bundle` + Turnip `libvulkan_freedreno.dylib`，当前仍在调试阶段），可直接在你自己的 GitHub 仓库运行 `.github/workflows/build-gpu-plugin.yml`（Actions `workflow_dispatch` / push 触发）。

---

## 2. 初始化工作区与锁定上游源码

在一个空工作目录（例如 `~/unixnu-ws`）下克隆本仓库并运行一键脚本：
```bash
mkdir -p ~/unixnu-ws && cd ~/unixnu-ws
git clone https://github.com/likeulike/perseus-ios16-port.git
bash perseus-ios16-port/scripts/setup-workspace.sh ~/unixnu-ws
```
脚本会自动按 `upstream.lock.json` 检出指定提交的 `UniXNU`（及其 `ArmCpu` / `DarwinBoot` / `GopFramebuffer` / `XnuPrelink` 子模块）与 `Mu-Silicium`（`uefi-perseus`），并自动部署 `UniXNU-sdm845-common`、`ios-16.7.16-20H392-unixnu` 以及 `external/patches/*.patch`。

然后按 `UniXNU` Linux 构建说明安装 XNU 交叉工具链（默认安装到 `/opt/unixnu-linux`）：
```bash
cd ~/unixnu-ws/UniXNU
sudo python3 scripts/linux/setup-toolchain.py
```

---

## 3. 准备两类外部输入文件

### 3.1 从你的小米 MIX 3 提取 Adreno 630 固件与原厂 DTB
在手机进入 TWRP Recovery 或已 Root 的 Android 系统下连接 ADB：
```bash
mkdir -p ~/unixnu-ws/perseus-ios16-port/firmware/adreno

# 1) 提取 Qualcomm A630 固件（如果手机在 TWRP，先挂载 /vendor）
adb pull /vendor/firmware/a630_gmu.bin ~/unixnu-ws/perseus-ios16-port/firmware/adreno/
adb pull /vendor/firmware/a630_sqe.fw  ~/unixnu-ws/perseus-ios16-port/firmware/adreno/
adb pull /vendor/firmware/a630_zap.mdt ~/unixnu-ws/perseus-ios16-port/firmware/adreno/
adb pull /vendor/firmware/a630_zap.b00 ~/unixnu-ws/perseus-ios16-port/firmware/adreno/
adb pull /vendor/firmware/a630_zap.b01 ~/unixnu-ws/perseus-ios16-port/firmware/adreno/
adb pull /vendor/firmware/a630_zap.b02 ~/unixnu-ws/perseus-ios16-port/firmware/adreno/
adb pull /vendor/firmware/a630_zap.elf ~/unixnu-ws/perseus-ios16-port/firmware/adreno/

# 2) 从你的 MIX 3 原厂 Android boot 分区提取 DTB（包含内存表与硬件节点）
adb shell "dd if=/dev/block/bootdevice/by-name/boot_a of=/tmp/stock_boot.img bs=4096" 2>/dev/null || \
  adb shell "dd if=/dev/block/bootdevice/by-name/boot of=/tmp/stock_boot.img bs=4096"
adb pull /tmp/stock_boot.img /tmp/stock_boot.img
extract-dtb /tmp/stock_boot.img -o /tmp/extracted_dtb
cp /tmp/extracted_dtb/01_dtbdump_*.dtb ~/unixnu-ws/perseus-ios16-port/firmware/boot_dtb_1.dtb
```
> 建议与 `upstream.lock.json` 中的 `firmware_sha256` 核对一致（部分 MIUI 版本 `a630_zap.*` 签名一致即可，若版本不同以本机 `/vendor/firmware` 为准）。

### 3.2 下载并解包 Apple iOS 16.7.16 (`20H392`) 官方 IPSW
从 `upstream.lock.json` 中的 Apple 官方链接下载 `iPhone10,3,iPhone10,6_16.7.16_20H392_Restore.ipsw` 到 `~/unixnu-ws/UniXNU/out/ipsw/20H392/`，并提取 `kernelcache.decompressed`、`20H392-all.darwinboot.trustcache` 及原始 `OS` / `Cryptex1,SystemOS` 镜像：
```bash
cd ~/unixnu-ws/UniXNU
python3 ./unixnu fetch -D ../perseus-ios16-port --os ios-16.7.16-20H392-unixnu \
  --ipsw /path/to/iPhone10,3,iPhone10,6_16.7.16_20H392_Restore.ipsw
```
（使用 `scripts/unixnu/udif.py` 或 macOS `hdiutil` 将 IPSW 内的 `OS` `.dmg` 与 `Cryptex1,SystemOS` `.dmg` 转为未压缩的 raw `.img`，供第 5 步组装 `userdata` 分区使用。）

---

## 4. 编译 UEFI 与 XNU 内核

```bash
cd ~/unixnu-ws/UniXNU
export UNIXNU_DEVICE=~/unixnu-ws/perseus-ios16-port
export UNIXNU_UEFI=~/unixnu-ws/uefi-perseus
export UNIXNU_ROOT=~/unixnu-ws/UniXNU

# 1) 生成板级编译配置
python3 ./unixnu defconfig perseus_ios16_mainline_defconfig -D "$UNIXNU_DEVICE" --os ios-16.7.16-20H392-unixnu

# 2) 编译 Mu-Silicium UEFI (SILICIUM_UEFI.fd)
python3 ./unixnu firmware -D "$UNIXNU_DEVICE" --os ios-16.7.16-20H392-unixnu --uefi "$UNIXNU_UEFI"

# 3) 编译 XNU 内核 + Perseus 驱动归档 + Prelink (kernel.macho)
python3 ./unixnu kernel -D "$UNIXNU_DEVICE" --os ios-16.7.16-20H392-unixnu \
  --kernelcache "$UNIXNU_ROOT/out/ipsw/20H392/kernelcache.decompressed"
```

---

## 5. 组装 `boot.img` 与 3-Window `userdata.simg`

### 5.1 制作可启动的 `boot.img`
**方案 A：CPU 显示基线版（推荐先用此版验证进桌面、触摸与按键）**
```bash
python3 ~/unixnu-ws/perseus-ios16-port/scripts/build-gpu-bootimg.py --no-gpu \
  --dtb ~/unixnu-ws/perseus-ios16-port/firmware/boot_dtb_1.dtb \
  --boot-out ~/unixnu-ws/perseus-ios16-port/build/perseus-cpu-boot.img
```

**方案 B：带 Adreno 630 Metal GPU 插件实验版（WIP）**
先在 GitHub Actions 运行 `.github/workflows/build-gpu-plugin.yml` 获得 `run-id`，然后执行：
```bash
python3 ~/unixnu-ws/perseus-ios16-port/scripts/build-gpu-bootimg.py --run-id <RUN_ID> \
  --dtb ~/unixnu-ws/perseus-ios16-port/firmware/boot_dtb_1.dtb \
  --boot-out ~/unixnu-ws/perseus-ios16-port/build/perseus-gpu-boot.img
```

### 5.2 制作小米 MIX 3 三窗口 `userdata.simg`（仅需刷写一次）
`PerseusUfs.cpp` 与 `PerseusPMGR.cpp` 在 MIX 3 `userdata` 分区（4K 扇区起始 LBA `0x2e0000`）内固定映射三个窗口：
- `0 GiB ~ 6 GiB`：只读 `OS`（Apple `20H392` OS raw 镜像）
- `6 GiB ~ 10 GiB`：只读 `SystemOS`（Apple `20H392` `Cryptex1,SystemOS` raw 镜像）
- `10 GiB ~ 12 GiB`：可读写 `Data`（GPT + HFS+ 分区；首次启动内核会自动创建 `/private/var` 骨架目录）

生成完整 12 GiB 稀疏刷机包：
```bash
python3 ~/unixnu-ws/perseus-ios16-port/scripts/build-userdata-image.py \
  --os-raw /path/to/20H392-OS.raw \
  --systemos-raw /path/to/20H392-SystemOS.raw \
  --out ~/unixnu-ws/perseus-ios16-port/build/perseus-ios16-userdata.simg
```
（如果之后仅需清空/修复坏掉的 HFS+ Data 窗口而不重写 OS 镜像，加 `--data-only` 生成约几十 KB 的稀疏修复包即可。）

---

## 6. 刷机与启动（重要提示）

1. **备份原厂数据**：刷 `userdata` 会覆盖手机安卓数据分区，请提前备份。
2. 手机进入 Fastboot 后先刷入一次 `userdata`：
   ```bash
   fastboot flash userdata perseus-ios16-userdata.simg
   ```
3. 使用临时引导启动 iOS（**不要盲目覆盖原厂 `boot`，保留安卓退路**）：
   ```bash
   fastboot boot perseus-cpu-boot.img
   ```
4. Windows 用户可使用仓库自带的 `tools/boot-perseus.ps1` 自动监听 Fastboot 或 TWRP Recovery 并完成重启引导：
   ```powershell
   powershell -ExecutionPolicy Bypass -File tools\boot-perseus.ps1 -ImagePath <path-to-boot.img>
   ```
5. **关机注意事项**：当前尚未完成干净关机/电源管理适配，在 iOS 下直接硬关机容易导致 Data 卷 HFS+ 出现脏块（`Runtime corruption detected on Data`），遇到无法进系统时可用 `--data-only` 生成的修复包单刷修复 Data 窗口。
