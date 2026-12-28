# 安装教程

**简体中文** · [繁體中文](../zh-TW/install.md) · [English](../en/install.md)

本教程带你在联想 Yoga Slim 7x 上从零构建并启动 macOS 27。熟悉 Linux 命令行的话，第一次完整走完大约需要半天，其中大部分时间花在下载和编译上。

> [!WARNING]
> - **只在备用机上实验**。下面的操作会改分区表和 EFI 系统分区（ESP），出错可能导致系统无法启动或数据丢失。
> - 全程**不写固件分区**，**不改 BootOrder**，每次只用一次性的 `BootNext` 启动 macOS。下次重启会自动回到原来的系统。
> - 项目不分发任何 Apple 系统文件或厂商固件。IPSW 需要你自己从 Apple 获取，固件取自你本机的 Linux / Windows。

## 目录

1. [准备工作](#1-准备工作)
2. [备份与恢复路径](#2-备份与恢复路径)
3. [给 macOS 分区](#3-给-macos-分区)
4. [准备工具链、内核缓存和系统盘](#4-准备工具链内核缓存和系统盘)
5. [生成本机配置（序列号与磁盘）](#5-生成本机配置序列号与磁盘)
6. [构建引导器与内核](#6-构建引导器与内核)
   - [6.2 灵动岛按需显示](#dynamic-island)
   - [6.3 压低菜单栏](#compact-menubar)
   - [6.4 替换菜单栏 Apple 图标](#menubar-logo)
7. [部署并启动](#7-部署并启动)
   - [7.1 无损增量更新与回退](#incremental-update)
8. [进入桌面后的设置](#8-进入桌面后的设置)
9. [免重装更新与版本升级](#9-免重装更新与版本升级)
10. [恢复与排错](#10-恢复与排错)

---

## 1. 准备工作

### 硬件

| 项目 | 要求 |
| --- | --- |
| 笔记本 | 联想 Yoga Slim 7x Gen 9（型号 **83ED**，国内名 YOGA Air 14s 骁龙版），X1E-78-100（12 核 / 32 GB，默认配置）。同型号 83ED 的 **X1P-64-100（10 核 4+3+3 / 16 GB）** 可用 `X1E_SOC=x1p-64-100-16g` 构建，见第 6 节；其他内存 / 核心组合未验证 |
| 存储 | NVMe 上至少 **100 GB** 未分配空间给 macOS（仅够最小验证，日常装软件建议 **≥ 200 GB**），Linux 侧另需约 **60 GB** 存放构建产物 |
| Mac | 一台 Apple 芯片 Mac：制作系统盘（第 4.2 步）必须用到，之后还用来编译 GPU Metal 插件、音频 HAL 插件和视频守护进程 |
| 可选 | 一个 USB-C 有线网卡（方便调试） |

### 软件

- Yoga 上保留 **Windows 11**，另装一个 **aarch64 Linux**（Arch / Omarchy、Ubuntu、Fedora 都可以），用 Limine、systemd-boot 或 GRUB 引导。之后所有命令都在这个 Linux 里执行。如果不想在 Yoga 本机划出第三个 Linux 分区，也可以仅保留 Windows 11 + macOS，在另一台 Linux / WSL2 主机上完成编译，再通过 Ubuntu Live U 盘部署到 ESP。
- Linux 软件包：`git`、`clang`、`lld`、`llvm`、`python3`、`make`、`patch`、`gptfdisk`（提供 `sgdisk`）、`efibootmgr`、`rsync`，以及 `uuid` 开发头文件。
- `/lib/firmware` 中需要有本机固件（项目只在本地读取，不会分发）：
  - `qcom/gen70500_gmu.bin`、`qcom/gen70500_sqe.fw`（GPU，来自 linux-firmware）
  - `qcom/x1e80100/LENOVO/83ED/`（GPU ZAP、ADSP、CDSP 等，来自发行版的 X1E 支持包，或从 Windows 驱动中提取）
  - `ath12k/WCN7850/hw2.0/` 和 `qca/`（Wi-Fi / 蓝牙，来自 linux-firmware）
- macOS **27.3（26C62）** UniversalMac IPSW。本项目实测基线为 **26C62**（[Issue #11](https://github.com/sqlsec/Snapdragon-Hackintosh/issues/11) 已反馈 `ipsw.me` 当前 `27.3` 默认返回 `26C62`）。若使用 `26C60` 等其他小版本：务必使用同一版本 IPSW 配套生成 `trustcache`（设置 `X1E_MACOS_BUILD=custom`）并核对 `vma2` 内核缓存与符号，不要与 `26C62` 产物混用。可用 [blacktop/ipsw](https://github.com/blacktop/ipsw) 查询最新下载地址：

```bash
ipsw download ipsw --macos --version 27.3 --urls
```

## 2. 备份与恢复路径

开始之前，先确认**至少有一个系统**能通过 Windows Boot Manager 或 Linux 引导器正常启动，再备份 ESP、GPT 和 UEFI 启动项：

```bash
git clone https://github.com/sqlsec/Snapdragon-Hackintosh.git ~/Snapdragon-Hackintosh
```

```bash
cd ~/Snapdragon-Hackintosh && sudo tools/backup-boot.sh
```

备份默认放在 `~/boot-backups/<时间>/`，里面有 `RESTORE.md`，写明了恢复命令。**把整个目录复制到另一台设备上。**

## 3. 给 macOS 分区

1. 如果 Windows 开了 BitLocker，先**暂停 BitLocker**。然后在 Windows 的“磁盘管理”里压缩 C 盘，腾出至少 100 GB 未分配空间。
2. 回到 Linux，确认未分配空间的位置：

```bash
sudo sgdisk -p /dev/nvme0n1
```

3. 在这段空间里依次新建两个分区：先是 APFS 分区，紧接着是 **501 MiB** 的 iSC 分区。iSC 分区前 500 MiB 放 iBootSystemContainer，最后 1 MiB 留给内核日志环。两个分区必须相邻，中间不能夹别的分区。下面的例子给 APFS 分 100 GiB：

```bash
sudo sgdisk -n 0:0:+100G -t 0:7C3457EF-0000-11AA-AA11-00306543ECAC -c 0:"macOS" /dev/nvme0n1
```

```bash
sudo sgdisk -n 0:0:+501M -t 0:69646961-6700-11AA-AA11-00306543ECAC -c 0:"iSC" /dev/nvme0n1
```

4. 再看一次分区表，记下新分区的编号（下文用 `pA` 表示 APFS 分区，`pI` 表示 iSC 分区）：

```bash
lsblk -o NAME,SIZE,PARTTYPENAME,PARTLABEL /dev/nvme0n1
```

> [!NOTE]
> 内置盘的 NVMe 驱动只允许写入**这两个 Apple 分区**，而且写入范围必须落在第 5 步算出的安全区间内。其他所有写入（Windows、Linux、ESP、GPT）都会在驱动里被拒绝。

## 4. 准备工具链、内核缓存和系统盘

这一步有两个来源：工具链和 Apple 内核缓存来自 DroidVM（Linux 上），系统盘来自一台 Apple Silicon Mac 上的 Apple 安装器。

### 4.1 工具链与内核缓存（DroidVM）

内核编译器、Kernel Collection 链接器和 IPSW 解包工具都来自 [macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM)。本项目默认它在 `~/Documents/Github/xnulinux-dvm`，放在别处的话请设置 `DVM_DIR`。

```bash
git clone https://github.com/Droid-VM/macOS-DroidVM.git ~/Documents/Github/xnulinux-dvm
```

按 DroidVM 仓库的 `REPO-LAYOUT.md` 完成下面两步：

| 步骤 | DroidVM 命令 | 本项目用到的产物 |
| --- | --- | --- |
| 构建环境 | `scripts/setup-env.py toolchain`、`x12377`、`sources` | `toolchains/`、`out/x12377/`、`out/k27/xnu` |
| Apple 内核缓存 | `scripts/product.py inputs`，用 DroidVM 自带的 `configs/macos-27.2-26B123.json` | `out/kc/kc27.bin` |

- 默认 `legacy` 使用 27.2（26B123）vma2 驱动搭配 27.3 系统盘。实验配置 `26C62` 使用同版 27.3 驱动，`26C62-control` 用 27.2 驱动做对照。
- DroidVM 仓库没有许可证，本项目不分发它的代码或补丁。维护者机器上对它的本地改动只是宿主环境适配：改用发行版自带 LLVM 的路径、不装 Darling / AppleClang、给较新的 clang 加 `-Wno-unused-but-set-global`。KC 保留哪些 Apple kext（`tools/stage1-kc/kc-keep-x1e.txt`）和 `__BOOTDATA` 段布局由 `build-kc-x1e.sh` 自己处理，不需要改 DroidVM 的 `kc-keep.txt` 或 `kc27-layout.py`。

### 4.2 系统盘（在 Apple Silicon Mac 上制作）

系统盘**不是**用 DroidVM 的 `product.py disk` 做的。维护者的做法（实测）：

1. 在 Mac 上用你自己下载的 `UniversalMac_27.3_26C62_Restore.ipsw` 通过 [tart](https://github.com/cirruslabs/tart) 安装一台虚拟机。这走的是 Apple 自己的安装器（Virtualization.framework），磁盘大小不要超过第 3 步的 `pA`：

   ```bash
   tart create x1e-mac --from-ipsw UniversalMac_27.3_26C62_Restore.ipsw --disk-size 100
   ```

   装出的 `~/.tart/vms/x1e-mac/disk.img` 是完整的 Apple Silicon 布局：第 1 个分区是 iBootSystemContainer（里面有 iSCPreboot、xART、Hardware 三个卷，都由 Apple 安装器生成，本项目不自己造），第 2 个分区是主 APFS 容器（System、Data、带 cryptex 的 Preboot），第 3 个分区是 Recovery（不需要）。维护者最初装的是更早的版本，后来在 Mac 上离线升级到 26C62；直接用 26C62 的 IPSW 安装应得到同样的结果（推断）。
2. 用 [xnulinux](https://github.com/AFK-surf/xnulinux) 的 `scripts/mk-macvm-disk.sh`（GPL-2.0，在 Mac 上运行）定制 Data 卷：本地用户与自动登录、跳过设置助理、关掉没有对应硬件的守护进程、把 cryptex 内容放到 dyld 不嫁接也能找到的位置等。`SRC=~/.tart/vms/x1e-mac/disk.img` 指定输入，产物是 `../macvm/mac.img`，同目录的 `mac.conf` 里有第 5 步要用的 `ROOT_UUID` 和 `BOOT_UUID`。这个脚本是为 xnulinux 的 hosted 场景写的：它需要 `GPU=` 指向一个 CPU Metal bundle（xnulinux 的 `gpu/xnu-cpu-metal`），最后几行会把镜像传进 xnulinux 虚拟机，没有那台虚拟机时这几行会失败，此时 `mac.img` 和 `mac.conf` 已经写好，可以忽略。

   > 如需[灵动岛按需显示](#dynamic-island)，在复制镜像前完成第 6.2 节的 Mac 操作。

3. 把 `mac.img` 拷到 Yoga 的 Linux 上，写入第 3 步建好的分区（**写之前务必再核对一次分区编号**）：

```bash
sudo losetup -Pf --show mac.img
```

假设上面输出 `/dev/loop0`，镜像里第 1 个分区是 iSC，第 2 个是 APFS：

```bash
sudo dd if=/dev/loop0p2 of=/dev/nvme0n1pA bs=4M conv=fsync status=progress
```

```bash
sudo dd if=/dev/loop0p1 of=/dev/nvme0n1pI bs=4M conv=fsync status=progress
```

```bash
sudo losetup -d /dev/loop0
```

APFS 容器比分区小没关系，第一次进入桌面后可以在线扩容（见第 8 步）。

## 5. 生成本机配置（序列号与磁盘）

本机专属的配置都放在 `config/machine.env` 里。这个文件已在 `.gitignore` 中，**不要提交，也不要分享给别人**。

**① 生成全新的序列号、MLB、ECID 和 MAC 前缀**（随机生成，格式合法，每台机器都不一样）：

```bash
tools/gen-identity.py
```

**② 读取磁盘布局**（只读）。脚本会算出安全写入区间、日志环位置和 APFS 容器 UUID：

```bash
sudo tools/detect-disk-layout.py /dev/nvme0n1 --write
```

**③ 填入 APFS 卷 UUID。** 4.2 第 2 步生成的 `mac.conf` 里已经有这两个值（`ROOT_UUID`、`BOOT_UUID`）；也可以在挂载了这个镜像的 Mac 上运行 `diskutil apfs list` 查看：

- `X1E_ROOT_UUID`：`Macintosh HD`（Role: System）卷的 UUID
- `X1E_BOOT_UUID`：Data 卷所在卷组（Volume Group）的 UUID，也就是 `Preboot/` 下那个目录的名字

打开 `config/machine.env`，确认 10 个字段都已填好。

## 6. 构建引导器与内核

```bash
tools/fetch-refs.sh
```

```bash
tools/build-unixnu-efi.sh
```

```bash
tools/stage1-kernel/prepare-tree.sh
```

```bash
tools/stage5-wifi/prepare-ath12k.sh
```

```bash
export X1E_MACOS_BUILD=custom
```

```bash
tools/stage1-kc/build-kc-x1e.sh
```

- `fetch-refs.sh` 浅克隆 UniXNU、DarwinBoot、Ath12kWifi 等参考仓库，放到 `refs/`。构建要用的几个固定在发布版本所用的提交上：UniXNU `60f7305`、DarwinBoot `5243c68`（`patches/efi/` 只能打在这个提交上）、lenzhang/UniXNU-xiaomipad8pro `223b22c`、NativeMetal `f884d7e`、Ath12kWifi `61c3fac`；`--update` 不会移动它们。`build-unixnu-efi.sh` 另外把 mu_basecore 固定在 `20fa8d2`，并在 refs 不在固定提交时停下。
- `build-unixnu-efi.sh` 生成 `build/efi/UniXNU.efi` 和 `DarwinBoot.efi`。
- `prepare-tree.sh` 把 `patches/xnu-x1e/` 打到 DroidVM 的 k27 内核树上。
- `prepare-ath12k.sh` 克隆 UniXNU/Ath12kWifi 的固定提交 `61c3fac`，打上 [Ath12kWifi-x1e-overlay.patch](../../patches/drivers/Ath12kWifi-x1e-overlay.patch)（AWDL / 隔空投送引擎和 WCN7850 数据通路修复），再下载锁定版本的 Linux、wpa_supplicant 源码，生成 `build/ath12k/src`。Wi-Fi 驱动 X1EWifi 和 wpa_supplicant 都从这里编译。
- `build-kc-x1e.sh` 编译内核和全部原生 kext，再与 Apple kext 链接成 `build/efi/kc-x1e.macho`，同时生成 `.adt`（设备树，包含你的序列号）和 `.gpuaddon`（Wi-Fi / 蓝牙固件包）。
- `build-kc-x1e.sh` 会自动把 Apple 开源的 [IONetworkingFamily-188](https://github.com/apple-oss-distributions/IONetworkingFamily/tree/IONetworkingFamily-188) 头文件克隆到 `build/`（APSL；已有副本可用 `IONETWORKING_DIR` 指定）。
- **X1P-64-100 / 16 GB 机型（可选配置）**：默认 ADT 按 12 核 X1E-78-100（4+4+4）和 32 GiB DRAM 生成。若是 10 核 4+3+3 的 X1P-64-100 + 16 GB（如 Yoga Slim 7 14Q8X9 83ED），在构建命令前设置 `X1E_SOC=x1p-64-100-16g`（等价于 `build_x1e_adt.py --soc x1p-64-100-16g`：10 个 MPIDR、14 GiB 高 DRAM、7P+3E）。CPU 调频的利用率分簇取样（`x1e-cpufreq`）和内存调频（`x1e-memlat`）的 SCMI 掩码会在运行时通过 `ml_get_cpu_number()` 探测 CPU 拓扑，探测失败时回退 12 核默认。对应启动项还需把 `cpus=12` 改为 `cpus=10`，并把 `x1e-gpu-va-gib=7` 改为 `x1e-gpu-va-gib=4`（16 GB 内存）；不设置 `X1E_SOC` 时行为不变。 贡献者在 26C62 上测试的 10 核构建还包含本地显示、NVRAM 和 ADSP 修复。仅合入机型适配时曾出现 WindowServer 循环崩溃。纯主线构建在 X1P 上的启动仍待验证。[社区实测 #59](https://github.com/sqlsec/Snapdragon-Hackintosh/pull/59)
- `X1E_MACOS_BUILD=custom` 跳过只对维护者那份 26C62 信任缓存的哈希校验。信任缓存要和系统盘是同一个 macOS 版本，用 4.2 里那个 IPSW 生成（只在本机 `build/` 里用，不要提交或分享）：

```bash
tools/build-trustcache.py --ipsw UniversalMac_27.3_26C62_Restore.ipsw
```

  工具从 IPSW 提取 StaticTrustCache 和 Cryptex1 的 SystemOS、AppOS 两个信任缓存，写入 `build/efi/kc-x1e.macho.trustcache`。默认保留原版 MenuBarAgent。若已按[第 6.2 节](#dynamic-island)修改镜像，请改用该节带 `--extra` 的命令。

> 构建脚本检测到 hosted `xnu.ko` 正在运行时会拒绝编译，防止把宿主机卡死。

### 6.1 可选的 26C62 内核与驱动

完成依赖和源码树准备后，以下步骤可替换默认 KC 构建。旧源码树需先备份本地改动，再用 `FORCE=1 tools/stage1-kernel/prepare-tree.sh` 重建，确保打入 0040–0042。从自备 27.3 IPSW 解出 `kernelcache.release.vma2`，解开 IM4P 内的 LZFSE 数据，存为 `build/26C62/kc-26C62-vma2.bin`。构建时校验 SHA-256。需要相机时，先把 `X1E_CAMERA_LINUX` 导出为本地 Linux v7.3.8 源码根目录，构建脚本只读取两组硬件寄存器规格，在构建目录生成表。

```bash
profile=26C62
tools/build-trustcache.py --ipsw UniversalMac_27.3_26C62_Restore.ipsw --out "build/xnu-x1e/$profile/efi/kc-x1e.macho.trustcache"
X1E_KC_PROFILE="$profile" tools/stage1-kc/build-kc-x1e.sh
```

如果 WindowServer 每约 5 秒中止一次，崩溃报告提到 `b3a8` 帧缓冲（菜单栏空白、没有桌面），用 `X1E_ADT_GAMUT=sRGB` 重新构建。其他情况不要设置，27.3 默认色域是 Rec2020。这个办法来自社区（#63），我们的 83ED 不需要。

`26C62-control` 对照组使用步骤 4.1 的输入。将 `profile` 改为该值，重新生成配套信任缓存并构建。各组产物分别位于 `build/xnu-x1e/<profile>/efi/`。部署前按步骤 2 备份，在步骤 7 用 `sudo tools/deploy-esp.sh --kc-profile 26C62` 选择实验组。回退时从 Linux 用默认命令部署已备好的 `legacy` 套件。首次上机曾意外复位，详见[实测记录](benchmarks.md)。

- **电池**。充电上限需将 `tools/macos/x1e-smc-boot.sh` 放到 `/usr/local/libexec/`，配套的 `com.x1e.smc-enable.plist` 放到 `/Library/LaunchDaemons/`，两者归 `root:wheel`。重启后检查 `system_profiler SPPowerDataType`。如需命令行读写限充阈值，可在 Yoga 上编译 `clang -O2 -arch arm64 -o /usr/local/bin/x1e-battery-set tools/macos/x1e-battery-set.c` 并做 ad-hoc 签名。`x1e-powerlog.sh` 提供 `status`、`enable`、`disable`、`guard 300 60`，用于可选的历史记录和 CPU 监测。
- **摄像头**。在所选启动项追加 `x1e-camera=3`。用 `bash tools/stage5-camera/build-macos.sh` 构建本地预览，`bash tools/stage5-camera/cmio/build.sh` 构建扩展和安装器。系统相机需另行签名并在系统设置中批准；实测用的是开发签名环境，默认设置下的激活待验。若没有 Apple 付费开发者签名环境，已在两台 83ED（`26C60`）实测可行的免开发者账号激活流程如下：
  1. 在 `unixnu.toml` 保留原默认项（`lp-sip0=2050`）不变，另增一条非默认临时维护项，仅将 `lp-sip0=2050` 改为 `lp-sip0=2051`（放开 `CSR_ALLOW_UNTRUSTED_KEXTS` 单个 bit，使 `sysextd` 放行 ad-hoc 签名，无需开启 `systemextensionsctl developer on`）。
  2. 为避免系统相机激活后 `WindowServer` 渲染隐私指示灯（`CASecureIndicatorLayer`）因缺少 `ExclaveOS` 资产而崩溃，挂载 `/System/Volumes/Preboot` 可写并补建软链接指向系统自带原版框架（重启后 `Preboot` 自动恢复只读，不修改任何 Apple 二进制）：
     `sudo ln -s /System/Library/PrivateFrameworks/SILManagerAssets.framework /System/Volumes/Preboot/Cryptexes/ExclaveOS/System/ExclaveKit/System/Library/PrivateFrameworks/SILManagerAssets.framework`（先 `mkdir -p` 创建父目录）。
  3. 手动从临时 `lp-sip0=2051` 入口启动一次，运行 `"/Applications/X1E Camera Extension.app/Contents/MacOS/X1ECameraInstaller"`，并在「系统设置 → 通用 → 登录项与扩展 → 相机扩展」启用 **X1E Camera**。
  4. 重启切回未修改的默认项（`lp-sip0=2050`），`systemextensionsctl list` 仍自动保持 `[activated enabled]` 并枚举 `X1E FaceTime HD Camera`，无永久性 SIP 降级。
- **NPU 实验**。两种 26C62 配置都包含 CDSP 驱动。在带 Hexagon 后端的 Linux LLVM 环境和 arm64 Mac 上分别运行 `bash tools/cdsp-npu/build.sh`，产物位于 `build/cdsp-npu/`。运行时另需本机 CDSP 固件、DSP 模块、RPC 库及签名的 `x1e-aned`。`ane_system/install-aned.sh` 会切换系统服务，配套回退脚本为 `rollback-aned.sh`。 [**Hexagon NPU 编译、部署与复测**](npu.md)

<a id="dynamic-island"></a>

**实验性 GPU 跨队列依赖跟踪**默认关闭。页表回收和缓冲区扩容无需开启此选项。仅在诊断时给独立测试项添加 `x1e-gpu-raw=1`。高并发负载下，依赖等待可能超时并拒绝提交。可在 IORegistry 查看 `X1EGpuRawWaitTimeout`。删除该参数并重启即可恢复默认路径。两种模式均保留显式栅栏同步。

### 26C62 基线新增：USB 音频、GPU 空闲回收与外接显示睡眠保护

当前 26C62 `X1E_USB4=1` 内核集合（`X1E_KC_PROFILE=26C62 X1E_USB4=1 tools/stage1-kc/build-kc-x1e.sh`）包含：

- **USB 音频（UAC1/UAC2）**：`tools/stage1-kc/kc-keep-x1e.txt` 保留 `AppleUSBAudio` 与 `IOAudioFamily`（110 项 fileset 同时包含 `IOPCIFamily`、`AppleAudioClockLibs`），USB 声卡/麦克风可枚举为原生 CoreAudio 设备；83ED 尚未验证物理 USB 采集。
- **GPU imported-BO 空闲回收**：imported BO 在 fence 完成后取消 pin，空闲 2000 ms 后清扫（`x1e-gpu-idle-unpin-ms=0` 关闭）；系统睡眠期间跳过清扫、休眠与时钟门控。可通过 IORegistry 属性 `X1EGpuIdleUnpins`、`X1EGpuIdleUnpinMiB`、`X1EGpuSlumberEntries` 观察。
- **深度睡眠保护（XNU 0047）与 GWDT 修复**：外接 DP/HDMI 在线时，XNU 跳过原生 `PSCI_CPU_SUSPEND` 与 RPMh DDR/MMNoC/ARC 撤票；板上跳过 GDSC/DISPCC 下电，GPU 跳过睡眠清扫/休眠/门控。`x1e-dp0d` 在唤醒 escort 期间将 `EBUSY` 视为借用所有权。用 `sysctl machdep.x1e_sleep` 查看 `ext=`、`rpmh_skip=`、`wdt=`。2026-12-28 实测：4K60 外接显示 **6 h 08 m Idle Sleep**、键盘唤醒、无重启。`debug.x1e_sleep_max=30` 仍有异常，不能用于验收。R1c/R1d DVFS 诊断/保护源码已合并且 host-tested（57 项），但当前基线未部署。

架构、验证命令与回退见[深度睡眠](sleep.md)。

### 6.2 可选：灵动岛按需显示（仅限 26C62）

**历史实测**（Yoga Slim 7x，macOS 27.3，默认机型 `Mac17,11`）：空闲时隐藏小黑胶囊，隔空投送或屏幕共享时仍显示活动卡片。保持默认启动参数即可。`x1e-notch-mode` 只改变面板几何，无法控制空闲状态。复核 4.95 和 4.96 的实机截图，活动胶囊上沿（`y=16` 行居中 145 像素）露出的黑色像素数从 48 降到 0（RGB 各通道均小于 10）。

**在 Mac 上制作镜像（第 4.2 步写盘前）**。以下是按实机记录整理的复现步骤，新脚本尚待真机复测。保留未修改的 `mac.img` 和原信任缓存，用镜像副本 `build/mac.img` 操作。已安装的机器应使用当前系统的离线副本，切勿用新镜像覆盖现有数据。需要 Python 3 和能识别 `arm64e.x1` 的 macOS 签名工具。以下命令在仓库根目录执行，任一步失败就停止。

```bash
hdiutil attach -imagekey diskimage-class=CRawDiskImage -nomount build/mac.img
diskutil apfs list
```

将 `diskN` 替换为刚挂接的镜像整盘编号，`diskXsY` 替换为其第 2 分区对应的 APFS 容器内角色为 **System** 的卷。核对 Physical Store 为 `diskNs2`，避开宿主系统和 Data 卷。仅在镜像可写时继续。

```bash
SYS="$PWD/build/island-system"
mkdir -p "$SYS" &&
sudo mount -t apfs -o rw,nobrowse /dev/diskXsY "$SYS" &&
python3 tools/macos/dynamic_island.py --system "$SYS"
```

[脚本](../../tools/macos/dynamic_island.py)检查系统版本、架构和五处原始指令，仅在副本中去掉硬件黑遮罩并将空闲胶囊的尺寸和圆角归零。它重新签名完整的 `.app`，校验签名，并将两个架构的 CDHash 写入同一模块。单独签名可执行文件会漏掉 `Info.plist` 绑定，实测会导致菜单栏进程崩溃。若输出目录已存在，先移走旧产物。

**将重签后的两个文件一起装入镜像**，检查通过后卸载。回到第 4.2 步时，使用修改后的镜像。

```bash
app="${SYS:?}/System/Library/CoreServices/MenuBarAgent.app"
src=build/dynamic-island/MenuBarAgent.app/Contents
python3 tools/macos/dynamic_island.py --system "$SYS" --check &&
sudo install -o root -g wheel -m 755 "$src/MacOS/MenuBarAgent" "$app/Contents/MacOS/MenuBarAgent" &&
sudo install -o root -g wheel -m 644 "$src/_CodeSignature/CodeResources" "$app/Contents/_CodeSignature/CodeResources" &&
codesign --verify --strict --all-architectures "$app"
```

```bash
sudo umount "$SYS" && hdiutil detach /dev/diskN
```

**在 Yoga 的 Linux 上配套生成信任缓存**。把同一次生成的 `MenuBarAgent.module` 复制到 Linux 仓库的 `build/dynamic-island/`。用下方命令替换第 6 或 6.1 节的信任缓存命令。默认 `legacy` 使用 `build/efi`。第 6.1 节需先设好 `profile`，将第一行改为 `out="build/xnu-x1e/$profile/efi"`，在构建 KC 前执行。

```bash
out=build/efi
export X1E_MACOS_BUILD=custom
tools/build-trustcache.py --ipsw UniversalMac_27.3_26C62_Restore.ipsw \
  --extra build/dynamic-island/MenuBarAgent.module \
  --out "$out/kc-x1e.macho.trustcache"
```

确认输出包含 `26C62` 和 `4 modules`，再按第 2、7 步备份 ESP 和 GPT，部署对应配置。重新签名后需重新生成配套缓存。镜像、应用和缓存只留在本地。

**验证与回退**。在 Yoga 的 macOS 终端确认依次输出 `26C62`、`Mac17,11` 和进程号。

```bash
sw_vers -buildVersion
sysctl -n hw.model
pgrep -x MenuBarAgent
```

发起屏幕共享，确认活动卡片出现。断开后等至少 15 秒，在内屏观察空闲状态。若菜单栏消失或要恢复常驻显示，离线恢复同版原始 `MenuBarAgent.app`，恢复配套的原信任缓存（或去掉本模块的 `--extra` 后重建），再按第 7 步部署。升级系统后不要复用旧补丁或模块。

<a id="compact-menubar"></a>

### 6.3 可选：压低菜单栏并保留灵动岛（26C60、26C62）

**26C60 实测**（Yoga Slim 7x，macOS 27.3，`Mac17,11`，1472×920 HiDPI）。菜单栏从 45 pt 降至 35 pt，活动卡片约 57×28 pt，上方留约 4 pt 空隙。这一步只替换一个资源文件，沿用原信任缓存。

**26C62 社区实测**。原始 SVG 的 SHA-256 与 26C60 相同。贡献者在已安装 MenuBarAgent 补丁的机器上重启后，测得 `NSScreen.visibleFrame` 顶部内缩 35 pt。开机后 5 分钟内 WindowServer 和 MenuBarAgent 的新增错误数为 0。该版本的活动卡片仍待目视确认。 [社区实测 #65](https://github.com/sqlsec/Snapdragon-Hackintosh/pull/65)

**原理**。WindowServer 从 `SystemAppearance.bundle/Contents/Resources/Assets.car` 里的矢量图 `Eraserhead_1986` 读取屏幕形状：
- 只有灵动岛时，菜单栏固定约 92 个物理像素（45 pt）；
- 有刘海时，菜单栏高度为刘海高度加 1 pt。

[脚本](../../tools/macos/compact_menubar.py)在这张图里加一个约 10.6×7.5 mm 的刘海，藏在灵动岛的位置；同时把灵动岛缩到原来的 85%，并上移到新菜单栏以内。脚本只读取你本机的 `Assets.car`，先用 SHA-256 核对其中的原始矢量图，再在副本中原位替换这一个数据块，并确认其余数据逐字节不变。结果写入 `build/compact-menubar/`。仓库不包含任何 Apple 文件，产物也只留在本地。macOS 自带 `compression_tool`，脚本用它做 LZFSE 编解码。

**在 Mac 上制作镜像（第 4.2 步写盘前）**。仿照第 6.2 节，挂接 `build/mac.img` 副本，并以读写方式挂载 System 卷，然后执行以下命令。也可以与第 6.2 节共用同一个挂载点。

```bash
SYS="$PWD/build/menubar-system"
mkdir -p "$SYS" &&
sudo mount -t apfs -o rw,nobrowse /dev/diskXsY "$SYS" &&
python3 tools/macos/compact_menubar.py --system "$SYS"
```

```bash
car=System/Library/CoreServices/SystemAppearance.bundle/Contents/Resources/Assets.car
sudo install -o root -g wheel -m 644 build/compact-menubar/Assets.car "${SYS:?}/$car" &&
sudo umount "$SYS" && hdiutil detach /dev/diskN
```

**已安装的机器（在 Yoga 的 macOS 终端里）**。需要 Python 3（命令行工具自带）。先在系统卷上生成产物，再备份原文件、替换并重启。实测本项目的引导方式下，`mount -uw /` 可以临时改写系统卷，重启后系统卷恢复只读。若这条命令报错，改走上面的镜像流程。

```bash
python3 tools/macos/compact_menubar.py --system /
```

脚本成功后再执行下一步。以下命令按系统构建号创建备份目录。如果目录已存在，命令会停止。此时先核对原备份与 `SHA256SUMS` 中 `original/Assets.car` 的校验值。

```bash
car=/System/Library/CoreServices/SystemAppearance.bundle/Contents/Resources/Assets.car
os_build=$(sw_vers -buildVersion) &&
backup="/var/root/SystemAppearance-$os_build-orig" &&
sudo mkdir -m 700 "$backup" &&
sudo cp -p "$car" "$backup/Assets.car" &&
sudo cmp "$car" "$backup/Assets.car" &&
sudo mount -uw / &&
sudo install -o root -g wheel -m 644 build/compact-menubar/Assets.car "$car" &&
sudo reboot
```

**验证与回退**。重启后菜单栏应明显变矮。发起屏幕共享或隔空投送，确认灵动岛活动卡片仍会出现。`shasum -a 256` 的结果应与 `build/compact-menubar/SHA256SUMS` 中 `Assets.car` 一行一致。对已改过的系统再运行脚本会报 `already patched`，不会叠加修改。要恢复原样，用备份覆盖回去，然后重启：

```bash
car=/System/Library/CoreServices/SystemAppearance.bundle/Contents/Resources/Assets.car
os_build=$(sw_vers -buildVersion) &&
backup="/var/root/SystemAppearance-$os_build-orig" &&
sudo test -f "$backup/Assets.car" &&
sudo mount -uw / &&
sudo install -o root -g wheel -m 644 "$backup/Assets.car" "$car" &&
sudo reboot
```

恢复后的哈希应与 `SHA256SUMS` 中 `original/Assets.car` 一行一致。升级系统后请根据新系统卷重新生成产物。`--island-scale`、`--depth` 等参数可以微调形状，但只有默认值经过实测。

<a id="menubar-logo"></a>

### 6.4 可选：替换菜单栏 Apple 图标

**26C62 实测**（Yoga Slim 7x，macOS 27.3）。菜单栏左上角的 Apple 是菜单项的 `U+F8FF` 标题由系统字体绘制，不是 `SystemAppearance.bundle/Contents/Resources/Assets.car` 里的 `Apple` 图片。27.3 下 `+[NSMenuBarImpl appleMenuItem]` 返回标题为 `U+F8FF`、`image = nil` 的 `NSMenuItem`；`NSMenuBarItemView` 用 `.AppleSystemUIFont`（`.SFNS-Regular`，20 pt）绘制，字体文件为 `/System/Library/Fonts/SFNS.ttf`。

[脚本](../../tools/macos/menubar_logo.py)只读取你本机的 `SFNS.ttf`。脚本先用 SHA-256 核对 26C62 原文件，再只在副本中替换 `U+F8FF`（`uniF8FF`，glyph id 2601）轮廓，保持 advance 宽度和其余 2,953 个 glyph 不变，结果写入 `build/menubar-logo/SFNS.ttf` 和 `SHA256SUMS`。仓库不包含任何 Apple 字体，产物只留在本地。不需要改信任缓存或签名；实测本项目的引导方式下 `mount -uw /` 可临时改写系统卷，重启后恢复只读。这一步只改字体 glyph；“关于本机”里的机型名称来自设备树，不受此步影响。

**在 Mac 上制作镜像（第 4.2 步写盘前）**。仿照第 6.3 节以读写方式挂载 System 卷（也可共用同一挂载点）后执行：

```bash
SYS="$PWD/build/menubar-system"
python3 tools/macos/menubar_logo.py --system "$SYS"
sudo install -o root -g wheel -m 644 build/menubar-logo/SFNS.ttf "${SYS:?}/System/Library/Fonts/SFNS.ttf" &&
sudo umount "$SYS" && hdiutil detach /dev/diskN
```

**已安装的机器（在 Yoga 的 macOS 终端里）**。从运行中的系统生成产物，备份原字体、替换并重启：

```bash
python3 tools/macos/menubar_logo.py --system /
font=/System/Library/Fonts/SFNS.ttf
os_build=$(sw_vers -buildVersion) &&
backup="/var/root/MenuBarLogo-$os_build-orig" &&
sudo mkdir -m 700 "$backup" &&
sudo cp -p "$font" "$backup/SFNS.ttf" &&
sudo cmp "$font" "$backup/SFNS.ttf" &&
sudo mount -uw / &&
sudo install -o root -g wheel -m 644 build/menubar-logo/SFNS.ttf "$font" &&
sudo reboot
```

**验证与回退**。重启后左上角菜单栏图标应变成 Arch。`shasum -a 256 "$font"` 的结果应与 `build/menubar-logo/SHA256SUMS` 中 `SFNS.ttf` 一行一致。`--check` 可在不写入的情况下校验源字体。要恢复原样：

```bash
font=/System/Library/Fonts/SFNS.ttf
os_build=$(sw_vers -buildVersion) &&
backup="/var/root/MenuBarLogo-$os_build-orig" &&
sudo test -f "$backup/SFNS.ttf" &&
sudo mount -uw / &&
sudo install -o root -g wheel -m 644 "$backup/SFNS.ttf" "$font" &&
sudo reboot
```

恢复后的哈希应与 `SHA256SUMS` 中 `original/SFNS.ttf` 一行一致。升级系统后请根据新系统卷重新生成产物。

## 7. 部署并启动

部署脚本在写入 ESP 前会检查各启动项的参数。按 [DarwinBoot 源码](https://github.com/UniXNU/DarwinBoot/blob/5243c68/DarwinBootPkg/Driver/DarwinBoot.c)，参数只能用 ASCII，含空格最多 1023 字节。可先运行 `python3 tools/check-bootargs-len.py`。`macos-dp` 还剩 22 字节，临时扩容请在 `macos` 项追加 `x1e-apfs-grow=1`，扩容后移除。

```bash
sudo tools/deploy-esp.sh
```

脚本会：

1. 备份 ESP 上已有的 `EFI/UniXNU/`；
2. 复制 `UniXNU.efi`、`DarwinBoot.efi`、`kc-x1e.macho*` 和 [config/unixnu.toml](../../config/unixnu.toml)，并逐个校验 SHA-256；
3. 用 `efibootmgr --create-only` 新建 “UniXNU (macOS)” 启动项（**不会加入 BootOrder**），再设置一次性的 `BootNext`。

重启后进入 UniXNU 菜单：

- **第一次启动请选 `macOS 27 (safe …)`**：使用 CPU 渲染，60 Hz，驱动最少。
- 进入桌面、装好 GPU 插件后，再改用默认的 `macOS 27 (90 Hz, native GPU)`。
- 完整启用的 Yoga：安装 USB-C 显示服务和摄像头工具，在 `macos-dp` 条目追加 `x1e-camera=3`，并设置 `[boot] default = "macos-dp"`。保留 `macos`（无 DP/摄像头回退）和 `macos-safe`（CPU 图形回退）。菜单默认等待 `timeout = 8` 秒，可用方向键选择其他启动项。

第一次启动会输出很多详细日志，这是正常现象。想再次进入 macOS 时，在 Linux 里重新执行 `sudo efibootmgr --bootnext <编号>`，或者在固件启动菜单（开机按 F12）里选 “UniXNU (macOS)”。

<a id="incremental-update"></a>

### 7.1 无损增量更新与回退

日常更新引导器、内核集合（`kc-x1e.macho*`）或 macOS 用户态组件时，可使用 `tools/update.py`。工具默认**只读预览**（对比已安装与候选产物的 SHA-256，不写入磁盘），加上 `--execute` 才会执行原子替换，且全程不触碰 APFS `Data` 卷、其他系统分区或 `BootOrder`。

1. **增量更新 ESP 引导器与内核**（在 Yoga 的 Linux 上自动识别 ESP；在 Windows 11 WSL2 挂载 ESP/XBOOTLDR 或外置 USB FAT32 启动盘时传入 `--esp <挂载点> --no-bootnext`）：

   ```bash
   sudo python3 tools/update.py esp
   sudo python3 tools/update.py esp --execute
   ```

   执行时工具会先离线核验 PE32+、`MH_FILESET`、ADT / `GpuAddon` 一致性、TrustCache 以及启动参数长度（≤ 1,023 字节），跳过 SHA-256 未变的文件，写前自动将整个 ESP 文件与主/备 GPT 分区表备份到 `build/update-backup/`，将内核套件（`KC`、ADT、`TrustCache`、`GpuAddon`）与菜单作为同一轮事务更新（中断时保留 `macos-prev` 可启动，重试时复用已校验的 `EFI/UniXNU/Payloads.prev/` 完整回退快照），保留 `unixnu.toml` 中用户自定义的 `[boot]` 设置、未知自定义 `[[entry]]` 条目与机型参数（如 `cpus=10`），并在双 ESP 环境下按目标分区 GUID 与加载器路径精确设置一次性 `BootNext`。若需切换实验配置可加 `--kc-profile 26C60`。
2. **增量更新 macOS 用户态组件**（覆盖已构建的 `NativeAdrenoMetalV2.bundle`、`X1EAudio.driver`、`x1e-vt-encoderd`、`x1e-bluetool`、`x1e-absentd`、`x1e-dp0d`，在 Yoga 本机或通过 SSH 远程执行）：

   ```bash
   python3 tools/update.py macos --target user@<Yoga 的 IP>
   python3 tools/update.py macos --target user@<Yoga 的 IP> --execute
   ```

3. **一键回退**：若新内核异常，开机在 UniXNU 菜单直接选择 `macOS 27 (previous kernel, rollback)` 即可启动上一版内核；需要永久回退 ESP 或用户态组件时（同样先预览、加 `--execute` 生效）：

   ```bash
   sudo python3 tools/update.py rollback esp --execute
   python3 tools/update.py rollback macos --target user@<Yoga 的 IP> --execute
   ```

   从备份目录回退时（`--from-backup`），只恢复 UniXNU 自己的文件，并补回 ESP 上缺失的其他引导文件。备份之后被其他系统更新过的引导文件保持不变。

## 8. 进入桌面后的设置

| 项目 | 做法 |
| --- | --- |
| **APFS 扩容** | 在启动参数里临时加上 `x1e-apfs-grow=1`，启动一次，容器就会扩满整个分区；**扩容完成后务必从 `unixnu.toml` 移除该参数** |
| **启动参数长度限制** | 仅限 ASCII，有效长度 **≤ 1,023 字节**（XNU `BOOT_LINE_LENGTH` = 1,024；`macos-dp` 占 1,001 字节，最长启动项占 1,012 字节，余 11 字节）。追加 `x1e-camera=3`、`x1e-apfs-grow=1` 等参数前先运行 `python3 tools/check-bootargs-len.py` |
| **关闭系统自动更新** | 避免 macOS 自动升级破坏已配套的 `26C62` 信任缓存与驱动基线：将 `/Library/Preferences/com.apple.SoftwareUpdate.plist` 中 `AutomaticDownload`、`AutomaticallyInstallMacOSUpdates`、`ConfigDataInstall`、`CriticalUpdateInstall` 设为 `0` |
| **新盘必查配置（自制盘防踩坑）** | 若按第 4.2 步自制全新系统盘，核对：① launchd 已禁用 `com.apple.watchdogd`（漏配会在开机 ~90 秒触发 `watchdogd exited` panic）；② `/Library/Preferences/com.apple.windowserver.plist` 与 `.GlobalPreferences.plist` 已设 `CAEnableFramebufferCompression=0`、`CAEnableIOSurfaceCompression=0`、`CAEnableDeepFramebuffer=0`（防黑屏仅见鼠标）；③ 已安装并签名 `x1e-absentd` |
| **GPU 加速** | 在 Mac（Apple Silicon 或 Intel `x86_64`）上先运行一次 `MAC_HOST=<你的 Mac> tools/stage4-native-metal/prepare-sources-on-mac.sh`（拉取 NativeMetal `f884d7e` 与 Mesa `85fda3b`，打上 `v59` 补丁并编译 Mesa），再运行 `MAC_HOST=<你的 Mac> tools/stage4-native-metal/build-bundle-on-mac.sh` 生成 `NativeAdrenoMetalV2.bundle`，再运行 `TARGET=user@<Yoga 的 IP> tools/macos/install-native-metal.sh` 安装 |
| **外接显示器 / 触控屏** | 在 Mac 上执行 `clang -O2 -arch arm64 -o x1e-dp0d tools/stage1-kc/native-display/x1e-dp0d.c`，把 `x1e-dp0d` 和 `x1e-display-ready.sh` 复制到 Yoga 的 `/usr/local/libexec/`，把 `org.x1e.dp0.plist`、`org.x1e.display-ready.plist` 复制到 `/Library/LaunchDaemons/`（属主 `root:wheel`），再从启动菜单选 `macOS 27 (90 Hz, native GPU, USB-C displays)`。3 个 USB-C 口都能接 DP 显示器，带触控的显示器一根线即可。2-lane HBR2 USB-C 扩展坞（Pin D/F 组合口的 DP→HDMI 桥片）会自动识别，按显示器 EDID 选 60 Hz 时序扩展桌面（如 2560×1440@60） |
| **Wi-Fi** | 在 Yoga 的终端执行 `sysctl -b debug.x1e_wifi_install > /tmp/i.sh && sudo sh /tmp/i.sh`，然后在菜单栏选择网络 |
| **蓝牙 / BLE** | 在 Mac 或 Yoga 的 macOS 上运行 `tools/stage5-bt/build-bluetool-macos.sh`。把 `build/stage5-bt/x1e-bluetool` 安装到 `/usr/local/libexec/`（若在 Linux 交叉编译，需在靶机补做 `sudo codesign -s - -f /usr/local/libexec/x1e-bluetool`），把 `tools/stage5-bt/org.x1e.bluetool.plist` 安装到 `/Library/LaunchDaemons/`，属主 `root:wheel`。加载前先接管 Apple 的 Mach 服务：`sudo launchctl disable system/com.apple.BlueTool && sudo launchctl bootout system /System/Library/LaunchDaemons/com.apple.BlueTool.plist 2>/dev/null; sudo launchctl enable system/org.x1e.bluetool && sudo launchctl bootstrap system /Library/LaunchDaemons/org.x1e.bluetool.plist`（或重启）。在控制中心打开蓝牙，确认 `system_profiler SPBluetoothDataType` 显示 `State: On` 且能配对设备；BLE 和隔空投送也依赖此项。 |
| **音频 / 传感器固件** | 把 `/lib/firmware/qcom/x1e80100/LENOVO/83ED/` 复制到 macOS 的 `/private/var/firmware/qcom/x1e80100/LENOVO/83ED/`。当前完整桌面启动项默认让内核音频引擎休眠（`x1e-audio=1`）：请在启动参数加入 `x1e-adsp-pas=2 x1e-audio=3`，或在系统内依次执行 `sysctl -w debug.x1e_adsp_pas=2`、等待 `debug.x1e_adsp_pas` 为 12（GLINK up）、执行 `sysctl -w debug.x1e_audio_ctrl=50`、等待 `debug.x1e_audio_status` 为 `st=70` 后重启 `coreaudiod` 让 `X1EAudioHAL` 连接。 |
| **低电量模式上限（可选）** | 在 Mac 上运行 `tools/macos/build-lowpowerd-macos.sh`，把 `/usr/local/libexec/x1e-lowpowerd` 和 `tools/macos/org.x1e.lowpowerd.plist` 安装为 `root:wheel` 并加载；它把 `NSProcessInfo.lowPowerModeEnabled` 镜像到 `debug.x1e_lowpower`。26C62 KC 仅在 TSENS 热上限以下应用已验证上限（CPU level 8 = 2515.2 MHz，GPU OPP 2 = 390 MHz）；用 `sysctl debug.x1e_lowpower debug.x1e_cpufreq_clusters` 读回。未安装守护进程时可执行 `sudo sysctl -w debug.x1e_lowpower=1` / `=0` 做受控测试（重启清除）。 |
| **音频 HAL / 视频硬件加速** | 在 Mac 上分别运行 `tools/stage1-kc/native-audio/hal/build-hal-on-mac.sh` 和 `tools/stage1-kc/native-video/daemon/build-daemon-on-mac.sh` |
| **守护替身与 Apple 账户（`x1e-absentd`）** | `config/unixnu.toml` 的 `k27-deny-exec` 会将 `mobileactivationd`、`ospredictiond` 重定向到 `/usr/local/libexec/x1e-absentd`（立即关闭其 Mach 服务连接）；`/usr/libexec/dasd` 保持启用，以便 DuetActivityScheduler 与 iCloud 照片同步正常工作。在 Mac 或 Yoga 上运行 `tools/stage4-absentd/build.sh`，安装已签名的 `sudo install -o root -g wheel -m 755 build/stage4-absentd/x1e-absentd /usr/local/libexec/x1e-absentd`；若复用的旧系统盘曾在 `launchd` 禁用过 `com.apple.mobileactivationd`、`com.apple.apsd` 或 `com.apple.fairplayd`，需执行 `sudo launchctl enable` 重新启用（否则登录 Apple 账户时 `akd` 会在同步 XPC 等待 `mobileactivationd` 上每次卡满 60s × 3 超时转圈） |
| **共享 Metal 着色器 / PCM 缓存** | 可选：在 macOS 上运行 `sudo tools/stage4-native-metal/prewarm-ro-pcm-cache.sh` 预热 `/Library/GPUBundles/NativeAdrenoMetal.cache/msl-modules-<osversion>`（供 Chromium/WebKit 等沙盒进程只读复用），并用 `tools/stage4-native-metal/sync-shared-air-cache.sh` 同步共享 IR3 缓存 |


<a id="usb4"></a>

### USB4、雷电和外接显示器

只接屏幕时，先按上表安装两个显示辅助程序，再选 `macos-dp`。使用 USB4 硬盘盒或雷电网桥时，先按 6.1 节准备 26C62 内核和信任缓存。在 Linux 下把 `/mnt/windows-ro` 换成自己的 Windows **只读**挂载点，用下面的 KC 构建命令替换 6.1 节对应命令。提取的固件保存在本机 `build/` 目录。

```bash
tools/usb4/extract-uc-fw.sh "/mnt/windows-ro/Windows/System32/drivers/QcUsb4Filter8380.sys"
X1E_KC_PROFILE=26C62 X1E_USB4=1 tools/stage1-kc/build-kc-x1e.sh
python3 tools/check-bootargs-len.py
```

采用默认的 `WIFI_ADDON=1`，让构建脚本打包 USB4 微控制器固件。脚本会运行 `verify_26c60.py --usb4-u1`。对于本 `26C62` DEVELOPMENT `X1E_USB4=1` 构建，`kc_layout_x1e.py` 会从 `__BOOTDATA` 增长预留中借出 2 页（可用 `X1E_KC_PRELINK_BORROW_PAGES` 覆盖，范围 1 到当前可用的 4 页 margin）给 native kext 的 `__DATA`，其余空段标记保持原地址；其它配置使用未修改的布局。按第 7 节一起部署配套的 KC、ADT、信任缓存及 GPU 附件。按上表安装 ADSP 所需的音频和传感器固件以及显示辅助程序。启动时选择 `macos-usb4`，其中已包含 `x1e-usb4=7` 和 DP 参数，占用 1023 字节中的 1012 字节。

**4K 级显示器 120 Hz**　`macos-dp` 和 `macos-usb4` 已包含 `x1e-dpr=2`。显示器和线缆支持 HBR3 四通道，且有 HBR2 带不动的模式时，外屏会直接以该刷新率启动，60 Hz 仍可在系统设置里选。带宽放不下 24 位色时，改用每通道 6 位加抖动。显示器声明的时序超出显示引擎的能力时，驱动保持分辨率和刷新率不变，缩短消隐区，这个时序不是显示器声明的。启动失败会退回 HBR2，直到下次插拔。部分应用的动画会跟随主显示器的刷新率，把外屏设为主显示器后可达到约 120 帧。画面不稳定时，可改选 60 Hz，或把参数改为 `x1e-dpr=1`，让链路保持 HBR2。[实测](benchmarks.md#release-26c60)

**在 macOS 核对连接**　左上为 Port 0，左下为 Port 1，右侧为 Port 2。显示器通过 USB-C 直连。换盘时拔下显示器线，接入硬盘盒。换回显示器前先弹出整块外置硬盘，等所有卷消失再拔线。

```bash
sysctl debug.x1e_typec_status debug.x1e_dp0_status
sysctl -n debug.x1e_usb4_status
diskutil list external
system_profiler SPDisplaysDataType
```

使用实测的 ASM246x 硬盘盒和 WD Blue SN570 时，核对目标口 `m=4`、`ds=1`、`spd=40G` 和 `link=G3x4`，再从访达确认预期的卷都已挂载。断开后可能仍显示上一次的速度。接屏时核对 `m=2`、`hpd=1` 和当前分辨率、刷新率。[实测数据](benchmarks.md#dec23)

在装有 Python 3 的 Yoga 上运行 `python3 tools/usb4/check_panel.py`，可对照 IORegistry 与系统信息中的雷电设备树，输出仅含状态和数量。检查硬盘盒时加 `--require-device`，检查雷电网桥直连时加 `--require-peer`。

**ASM246x 重插后能看到硬盘盒但找不到磁盘**。在 P0 或 P1，若 USB4 路由器为 `174c:2463`，且初次扫描只发现两级 `1b21:2463` PCIe 桥，驱动会每隔 50 毫秒复查一次 `03:00.0`，最多 30 次。只有连接代次和路由仍匹配、连续两次读到同一 NVMe 端点，才配置它。用 `diskutil list external` 和访达核对磁盘及挂载状态。单凭 `spd=40G` 或雷电面板中的硬盘盒无法确认磁盘已就绪。P2 沿用原流程。

若 USB4 启动失败，留空该口，显示器改用工作正常的端口。下次启动可选 `macos-dp` 回到单独使用 DP 的配置。默认构建为 `X1E_USB4=0`。手动写寄存器、强制断链等硬件实验需要在 `X1E_USB4=1` 的基础上另加 `X1E_USB4_LAB=1` 编译。

### YogaStatus 菜单栏（可选）

[YogaStatus.app](../../tools/macos/yogastatus/) 是从 OPP `userland/menubar` 移植的 profile 驱动菜单栏监控（BSD-2-Clause-Patent，版权归 yzddmr6 与贡献者；见 `tools/macos/yogastatus/ORIGIN.toml`、`LICENSE`、`AppIcon.icns.license`）。它通过 `boards/yoga-83ed/status-profile.json5` 显示 CPU（3 簇频率）、内存、网络、电池、GPU 频率/温度、刷新率与亮度；已省略 SM8750 的 boot-switch 与自动旋转控制。

在 Mac 上运行 `tools/macos/build-yogastatus-macos.sh build/yogastatus` 构建并 ad-hoc 签名（构建内含 `codesign --verify --deep --strict`）。宿主测试：`python3 tools/run-host-tests.py yogastatus-build yogastatus-format yogastatus-version yogastatus-localization yogastatus-popover`。在 Yoga 上以 root 运行暂存的 `install-yogastatus-macos.sh`：它会把已有路径备份为 `.old-YYYYMMDD`，安装 `/Applications/YogaStatus.app`、`/Library/Application Support/YogaStatus/{profile.json5,VERSION,NOTICE}` 与 `/Library/LaunchAgents/org.x1e.status.plist`，并校验签名、plist 与二进制 SHA-256。回滚运行 `rollback-yogastatus-macos.sh [YYYYMMDD]`。可通过 SSH 做无界面快照：`YogaStatus -ProfilePath "/Library/Application Support/YogaStatus/profile.json5" -SnapshotPath /tmp/status.png -SnapshotExpanded YES`。电源功率项在没有 `PowerTelemetryData` 实测输入时使用实测电芯充电功率（`Voltage × InstantAmperage`），`AdapterDetails.Watts` 只标注为额定；温控行合并 `NSProcessInfo.thermalState` 与内核 TSENS 状态（`debug.x1e_tsens` 的 `thr=`）。`X1EBattery.h` 按 OPP 同样的键发布 `PowerTelemetryData`（`SystemVoltageIn/SystemCurrentIn/SystemPowerIn`、`BatteryPower`、`SystemLoad`），输入值来自 battmgr 的 `USB_VOLT_NOW`/`USB_CURR_NOW`；X1E ADSP 固件应答时显示实测输入，否则输入保持 0 并回退到实测电芯功率。YogaStatus 只用普通 `NSStatusItem`，不修改 Dynamic Island 或圆角文件。

> **被禁用守护进程的替身（`x1e-absentd`，必需）**。在 Mac 上运行 `tools/stage4-absentd/build.sh`（或在 Linux 上把 `MACOS_SDK` 指向 macOS SDK 后运行），把产物安装到 `/usr/local/libexec/x1e-absentd`（`root:wheel`，权限 `755`），并做 ad-hoc 签名：`sudo codesign --force --sign - /usr/local/libexec/x1e-absentd`。缺少这个 `k27-deny-exec` 替身时，被禁用的 `dasd`、`mobileactivationd`、`ospredictiond` 不会回应它们的 Mach 服务，邮件、信息、日历、TV、音乐等 App 会在启动时卡死。

**电池功率遥测与 YogaStatus 0.2.2（83ED / 26C62 实测）。** X1E 内核现在读取 `pld-pep@81f30000` 的固件 PLD 环并发布 `PowerTelemetryData`（`SystemPowerIn` = 实测 `PSU_USB` 输入，`BatteryPower` = 电量计功率，`SystemLoad` = 输入减电池；PLD 只报功率，因此电压/电流保持 0），同时提供 `debug.x1e_power` 输出 1000 ms / 100 ms 环；移除了不受支持的 battmgr USB 属性查询。`BAT_STATUS.temperature` 按有符号百分之一摄氏度解码，不再误作 deci-Kelvin。YogaStatus 显示实测充电输入和菜单栏功率，不再拿标称 `AdapterDetails.Watts` 当实测，只有无测量值时才回退显示 `额定 65 W`；温控读取 `debug.x1e_tsens` 的 `thr=` 内核热状态，并兼容旧版电池温度缩放。83ED / 26C62 实测 PLD `PSU_USB` 为 29.83–36.71 W（随负载变化），与 `PowerTelemetryData` 一致；电池温度 29.5°C、`thr=0`。宿主测试 `battery-policy`、`yogastatus-build`、`yogastatus-format`、`yogastatus-version`、`yogastatus-localization`、`yogastatus-popover` 全部通过（6/6）。

## 9. 免重装更新与版本升级

扩展宿主 CLI `python3 tools/x1e-update.py` 实现 YGAP-01/02/03。它只操作目录树，逐文件校验 SHA-256，支持 `--dry-run`，并有意拒绝对真实块设备替换 System/Preboot。可在 macOS 或 Ubuntu Live 中运行；若 macOS 的 FAT ESP 子目录写入失败，请从 Ubuntu Live 对已挂载 ESP 运行。

**增量 ESP 与用户态更新（PR #55）。** 增量 ESP/用户态更新与回退由 `tools/update.py` 实现，见[第 7.1 节](#incremental-update)。事务更新器校验 PE32+、MH_FILESET KC、ADT/GpuAddon 一致性、trustcache 模块与 1,023 字节 boot-args 上限，跳过 SHA-256 未变文件，写入前备份 ESP/GPT，把上一套一致内核轮换到 `Payloads.prev/`，保留自定义 `[boot]` 设置与条目，并添加 `macos-prev` 回退项。`tools/x1e-update.py` 提供下方扩展工具命令，并将 `esp`、`macos`、`rollback` 委托给 `tools/update.py`，不重复实现。不会触碰 APFS Data 或 `BootOrder`。

宿主测试：`python3 tools/test_update.py` 覆盖事务更新器；`python3 -m unittest discover -s tests -p 'test_update.py' -v` 覆盖扩展工具包。扩展 ESP/用户态面板在本机 Yoga 的实际执行仍为 `PENDING_USER`。

**更新前后版本核对：**

```bash
sw_vers -productVersion -buildVersion   # 期望 27.3 / 26C62
sysctl kern.osrelease                    # 27.3.0
sysctl debug.x1e_fastrpc_status debug.x1e_als_status debug.x1e_dp0_status
```

**同版本组件更新（不写 Data 卷）：** 生成带清单的确定性 tar 项目映像，只规划并应用到目标目录（ESP 或独立挂载的项目根目录）。`--forbid-prefix` 阻止 Data 路径；必须先 dry-run 并保留备份。

```bash
python3 tools/x1e-update.py manifest build --tree <staged-project> --version 1.0 \
  --build 26C62 --component project --out <staged>/project-manifest.json
python3 tools/x1e-update.py image build --tree <staged-project> --version 1.0 \
  --build 26C62 --component project --out <staged>/project.img
python3 tools/x1e-update.py image verify --image <staged>/project.img --read-only
python3 tools/x1e-update.py backup --root <mounted-target> --archive <backup>.tar \
  --label pre-update --dry-run
python3 tools/x1e-update.py plan-update --source <staged-project> --target <mounted-target> \
  --forbid-prefix <mounted-data-root> --delete-extra --out plan.json
python3 tools/x1e-update.py apply-update --plan plan.json --backup-dir <backup-dir> --dry-run
python3 tools/x1e-update.py apply-update --plan plan.json --backup-dir <backup-dir>
```

回滚同样是先 dry-run：

```bash
python3 tools/x1e-update.py rollback-update --backup-dir <backup-dir> --dry-run
python3 tools/x1e-update.py rollback-update --backup-dir <backup-dir>
```

**换 macOS 版本但保留 Data（仅离线根目录）：** 工具替换 System/Preboot 内容，更新前后对 Data 树做指纹对比，并拒绝路径重叠或真实块设备目标。可先在 Tart VM 或显式挂载的离线镜像上演练；真实 Yoga 的替换仍需经批准的备份/`asr` 流程，当前标为 `PENDING_USER`。

```bash
python3 tools/x1e-update.py probe-layout --diskutil-plist layout.plist --out layout.json
python3 tools/x1e-update.py plan-upgrade --layout layout.json --source-version 26C60 \
  --target-version 26C62 --source-system <new-system> --source-preboot <new-preboot> \
  --target-system <mnt-system> --target-preboot <mnt-preboot> \
  --data-root <mnt-data> --backup-dir <backup-dir> --out upgrade-plan.json
python3 tools/x1e-update.py apply-upgrade --plan upgrade-plan.json --dry-run
python3 tools/x1e-update.py apply-upgrade --plan upgrade-plan.json
python3 tools/x1e-update.py rollback-upgrade --backup-dir <backup-dir> --dry-run
```

**备份、恢复、trust cache 与 cryptexd 的 Preboot 目录（#42）：**

```bash
python3 tools/x1e-update.py restore --archive <backup>.tar --target <mounted-target> --dry-run
python3 tools/x1e-update.py trust scan --root <staged-project> --out trust-scan.json
python3 tools/x1e-update.py trust module --from-scan trust-scan.json --out module.trustcache
python3 tools/x1e-update.py trust verify-module module.trustcache
python3 tools/x1e-update.py repair-preboot --root <mounted-preboot> --apply
```

`repair-preboot` 创建 `com.apple.security.cryptexd` 状态目录（`0705`、`root:wheel`），避免 cryptexd 在只读 Preboot 上执行 `mkdirat` 失败。先确认目标挂载点；在在线系统上先 dry-run，确认只读状态后再决定是否重新挂载。同版本更新器尚未在本机 Yoga 的真实 ESP 上执行；宿主测试与离线根目录升级测试已验证，真机部署在测试包中标为 `PENDING_USER`。

### 诊断脚本与状态快照（2026-12-28 更新）

只读诊断脚本（输出脱敏证据，不写 ESP/ADT/NVRAM）：

```bash
bash tools/perf-suite/display-dp-diag.sh                      # #36/#39 几何、X1EExternal*、光标/WindowServer 计数
bash tools/perf-suite/battery-power-diag.sh --samples 12 --interval 5  # #43 充放电电流、容量、功耗汇总
bash tools/perf-suite/als-diag.sh                            # YGAP-04 SNS/FastRPC/ALS 状态；--enable 仅写易失 debug sysctl
bash tools/perf-suite/audio-coldstart-diag.sh                # ADSP/音频 HAL/扬声器/麦克风冷启动状态
bash tools/perf-suite/video-decode-diag.sh                   # #41 VPU/VT-DS/回退标记证据
bash tools/perf-suite/touch-cursor-diag.sh                   # #39 触控/光标证据
python3 tools/perf-suite/x1e-triage.py <logs-or-dir>         # 日志签名计数与脱敏
```

**当前基线（2026-12-28，实测）**：`main` 已包含睡眠、外接显示、USB 音频、GPU 空闲回收与 OPP 布局对齐修改，并合入 R1c DVFS 源码：**57 项 host tests 通过**，pins audit OK，模板最长 boot-args `1013/1023 B`。Ubuntu Live 只读核对 macOS ESP 与 2026-12-28 07:40 部署一致：`kc-x1e.macho` `2060c71f…`、ADT `6aa185c6…`、gpuaddon `e16b285c…`、trustcache `e005bbf6…`、`unixnu.toml` `64911d47…`、`UniXNU.efi` `33ea3f5b…`、capsule `7741cdcb…`；`BootOrder=0001,0002,0000`、`BootNext` 缺失。基线功能包括 4K60 外接 DP/HDMI（2-lane HBR3/EDID）、外接显示睡眠保护 + GWDT escort（实测 6 h 08 m Idle Sleep）、PLD 电池遥测 + YogaStatus 0.2.2、隐藏 Wi-Fi 名称扫描、KC 内置 USB Audio、GPU 空闲 BO 回收、相机/CMIO 与可选 USB4。R1c DVFS 诊断/保护仅合入源码、尚未部署；`debug.x1e_sleep_max=30` 仍异常。

**历史 2026-12-21 快照**：以下段落保留自 2026-12-21，其中“当前集成分支状态”指的是当时，而非当前分支。

当前集成分支状态：31 项 host tests 通过；集成 26C62 KC/ADT + CMIO 维护 TOML（`macos-cmio`，`lp-sip0=2051`，默认仍 `macos-dp`）已于 **2026-12-21 UTC 经一次获准 Ubuntu Live 会话部署并启动**（全量 ESP 备份、读回哈希、`BootOrder`/`BootNext` 未改、3 次正常重启）。低电量模式 CPU/GPU 上限与 AC 满电电池字段已在新 KC 直接验证；SAC DM72u 4K 外接与拔电测试仍为 **PENDING_USER**。NativeMetal bundle `0a65110c…` 与新 KC 配对通过 `gl_mipmap_test`（旧备份 `c4b488cb…`），Photos `CAMetalLayer setPixelFormat` 已修（用户确认相片正常）；Weather 15:51 的 `CAMetalLayer setPixelFormat` 崩溃已由 bundle `1f1e5289…` 的 Weather XR 策略修复（进程/窗口存活，画面待目视确认）；#41 4K HEVC 解码仍为 `decOk=0` / VT-DS `-12903`，`x1e-vtpv-dec-disabled` 软件回退开关已实测。上游 #31–#33 修复后仍有 ALS `ambient_light:0`、早期时钟 `Dec 2`、AWDL/IPv4 残余；新 ADT/KC 已出现 `IORTC`/platform-name；#42 `repair-preboot` 仅在离线根目录测试（live Preboot 未改）；CMIO 扩展已安装为 `[activated waiting for user]`，用户启用/验证为 **PENDING_USER**；PR #29 睡眠保持禁用（`x1e_sleep_enable=0`）；USB4 保持 opt-in 且 U1 仅 26C60（`X1E_USB4=0`）。其它物理验收为 **PENDING_USER**；不宣称 Sealed/SSV/FileVault/在线 OTA/SEP。

**晚间真机更新（2026-12-21 UTC）：** 一次 Ubuntu Live 会话完成新 KC/ADT + CMIO TOML 部署及物理验证：CMIO 维护启动激活（`X1E Camera [activated enabled]`，默认 `lp-sip0=2050` 保持）、相机枚举/CMIO 干净抓帧/Photo Booth 干净；DM72u 4K 镜像 + Quartz 扩展（两个独立屏）、镜像↔扩展两轮、双屏点击、热插拔恢复与计数器检查（`X1EExternalFetch=Yes`、外接 fallback 0）；电池放电/充电/低电量测量；新 KC+bundle `gl_mipmap_test` `GL_MIPMAP_OK`。腾讯会议预览有白块而 X1E Camera 直连/CMIO 抓帧/Photo Booth 干净（腾讯渲染问题，未解决）；`battery-power-diag.sh` 已修正 64 位 signed 电流与 W。仍延后：3 次正常关机、AirPods/AirDrop、live Preboot 修复、USB/dock 其余物理、远程 GitHub 更新。证据：`local-recovery/26c62/next-goal/phase7c-physical-results.md`。

## 10. 恢复与排错

- **Metal 着色器 / Clang PCM 缓存排错**：沙盒浏览器会将编译后的 MSL/IR3 着色器持久化到 `<应用缓存>/com.apple.metal/x1e-nmv2-v1/`，并只读复用 `/Library/GPUBundles/NativeAdrenoMetal.cache/msl-modules-<osversion>`。如需排查缓存问题，可设置 `NATIVE_METAL_DISABLE_RO_PCM=1` 关闭只读共享 PCM，或设置 `NATIVE_METAL_DISABLE_DISK_CACHE=1` 禁用磁盘着色器缓存。
- **Metal AIR-to-IR3 并行着色器编译调优**：`NativeAdrenoMetalV2` 默认启用 4 槽并行 AIR-to-IR3 编译池（`NATIVE_METAL_AIR_COMPILER_WORKERS=1..8`）并并行编译冷启动 VS/FS 管线阶段。调试时可设 `NATIVE_METAL_AIR_COMPILER_WORKERS=1` 退回单槽串行编译，或通过 `NATIVE_METAL_AIR_COMPILER_IDLE_MS=<ms>` 调整空闲释放超时。
- **“照片”启动退出或图库缩略图空白（[社区实测 #5](https://github.com/sqlsec/Snapdragon-Hackintosh/issues/5)）**。主线已合入 Photos/Color XR 像素与色域修复（PR #10，`b7acd86`），可选 `X1E_PHOTOS_XR=1` 构建现已同时修复 Color LCD 下“所有照片 / 月 / 年”图库缩略图空白与 NEON 554 写回（详见 [Photos XR 说明](../../tools/stage4-native-metal/photos/README.md)；默认仍为 `X1E_PHOTOS_XR=0`）。若仍在使用旧版或日志出现 `unsupported extended range format`，可将内屏颜色描述文件从 Color LCD 临时切为 sRGB IEC61966-2.1，再打开“照片”，遇到恢复提示选“不重新打开”。
- **16 GiB / X1P-64-100 的 83ED（社区实测）**。Yoga Slim 7 14Q8X9（83ED，X1P-64-100，10 核 4+3+3，16 GB）使用 `X1E_SOC=x1p-64-100-16g` 构建 ADT（`dram-base=0x880000000`、`dram-size=0x380000000`、10 个 MPIDR、7P+3E），启动项设 `cpus=10` 和 `x1e-gpu-va-gib=4`；补丁 0035 在 12–16 GiB 区间把 `hw.memsize` / `mem_actual` 归整为 16 GiB。仅 16 GiB 内存的 Slim 7x 物理 DRAM 区间见[社区实测 #9](https://github.com/sqlsec/Snapdragon-Hackintosh/issues/9)（`0x800000000 .. 0xC00000000`，32 GiB 为 `0x800000000 .. 0x1000000000`）。
- **其他机型（[移植讨论 #7](https://github.com/sqlsec/Snapdragon-Hackintosh/issues/7)）**。在 Linux 下运行 `python3 tools/board-info.py` 读取板型、CPU 拓扑、NVMe 控制器和内屏模式。ADT 默认仍为 83ED 的 12 核 X1E-78-100 和 32 GiB 布局，可用 `build_x1e_adt.py --soc` 选择内置配置，或用 `--mpidrs`、`--dram-base`、`--dram-size`、`--ecore-count` 覆盖；X1P-42-100 等其他机型适配欢迎在 #7 汇总。
- **2-lane USB-C 扩展坞显示**。Pin D/F 两通道组合口（DP Alt Mode + USB3）上的 DP→HDMI 桥片使用专用重试训练，外接桌面按显示器 EDID 选 60 Hz 时序（HBR2 ×2 最高 2560×1440@60；HBR2 ×1 或 RBR 为 1080p50/60）。4-lane 直连显示器保持主线时序。若训练卡在 0x11（见 `debug.x1e_dp0_status`），`x1e-dp0d` 会先重试 HBR2 再退到 2.7G；重新插拔扩展坞可回到 5.4G×2。

- **冷启动后时钟停在 `2026-12-02` 无法同步（实测）**。`ArmDTPlatform` 在无硬件 RTC 读回时以 `2026-12-02` 作为开机底值，联网后由 `timed` 通过 NTP 校回。若本机代理工具开启了 **TUN + Fake-IP** 模式，需对 UDP 123 配置直连（`DST-PORT,123,DIRECT`）并在 `fake-ip-filter` 中排除 `time.apple.com`、`time.asia.apple.com`、`time.euro.apple.com` 与 `time*.g.aaplimg.com`，否则 `timed` 会因 Fake-IP 超时无法校时。
- **「系统设置 → 用户与群组」修改登录密码报 `5103`（实测）**。由于缺少 Apple SEP，`SecureToken` 不可用，属于当前架构限制而非装机损坏。
- **Apple 账户登录卡住并超时（`akd` 返回 `-7029`）或 iCloud 照片不同步（[社区实测 #69](https://github.com/sqlsec/Snapdragon-Hackintosh/issues/69)）**。Wi-Fi 驱动必须上报 en0 链路质量；可用 `echo 'show State:/Network/Interface/en0/LinkQuality' | scutil` 检查（应返回 20、50 或 100，而不是缺失或 -2）。iCloud 照片同步还需要 DuetActivityScheduler：不要把 `/usr/libexec/dasd` 放进 `k27-deny-exec`（默认 `config/unixnu.toml` 已不包含它）。
- **已知预期现象（勿误判为故障）**。冷启动 Wi-Fi 自动关联约需 90–100 秒；开机偶发一次 `locationd` 报告（系统自动拉起）与日志里的 `MTLAssetUpgraderD` / `akd BAA failed` 均属已知背景噪声，不影响日常使用。
- **macOS 卡住或黑屏**：长按电源键关机，再开机就会按原来的 BootOrder 回到 Windows 或 Linux。
- **查看上一次启动的内核日志**：macOS 的驱动会把日志写到 iSC 分区尾部的 512 KiB 环形缓冲区。回到 Linux 后执行：

```bash
sudo tools/fetch-xnu-log.sh
```

- **启动项弄乱了**：按备份里 `RESTORE.md` 的说明恢复 ESP 和启动项。
- **只想卸载 macOS**：删除 ESP 上的 `EFI/UniXNU/`，用 `efibootmgr -b <编号> -B` 删除 UniXNU 启动项，再删掉 APFS 和 iSC 两个分区。

提交 Issue 时请附上 `fetch-xnu-log.sh` 的输出和你的 macOS 版本，**删掉其中的序列号和 UUID**。
