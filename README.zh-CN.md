<p align="center">
  <img src="docs/assets/elite-circuit.webp" alt="Snapdragon X Elite" width="100%">
</p>

<h1 align="center">Snapdragon Hackintosh</h1>

<p align="center">
  <b>在骁龙 X Elite 笔记本上，从 UEFI 直接启动 macOS 27</b><br>
  联想 Yoga Slim 7x · X1E-78-100 · 12 核 Oryon · Adreno X1-85 · macOS 27.3（26C62）
</p>

<p align="center">
  <a href="README.md">English</a> · <b>简体中文</b> · <a href="README.zh-TW.md">繁體中文</a>
</p>

<p align="center">
  <a href="https://apple.sqlsec.com/">官网</a> ·
  <a href="docs/zh-CN/install.md">安装教程</a> ·
  <a href="docs/zh-CN/benchmarks.md">跑分与优化</a> ·
  <a href="docs/zh-CN/architecture.md">工作原理</a> ·
  <a href="CONTRIBUTING.md">参与贡献</a>
</p>

---

> [!WARNING]
> 这是实验性软件，按现状提供。安装可能导致设备无法启动或数据丢失，请先备份，只在备用机上尝试。本项目由社区独立开展，开源、非营利，与 Apple、高通、联想均无隶属关系。项目**不分发**任何 Apple 系统文件和高通、联想固件。

## 这是什么

Snapdragon Hackintosh 让 macOS 27 **直接跑在骁龙 X Elite 笔记本上**：不用虚拟机，也不借 Linux 宿主。启动链为：

```
原厂 Insyde UEFI → UniXNU 引导菜单 → DarwinBoot → XNU（EL1，Gunyah 在 EL2）+ 原生驱动
```

内核基于 Apple 开源的 XNU 12377.121.6。默认 `legacy` 使用 27.2（26B123）vma2 驱动搭配 27.3 系统盘。实验配置 `26C62` 使用同版 27.3 驱动，`26C62-control` 用 27.2 驱动做对照。见[12 月 19 日实机进展](docs/zh-CN/benchmarks.md#dec19)（历史：[12 月 18 日](docs/zh-CN/benchmarks.md#dec18)、[12 月 16 日](docs/zh-CN/benchmarks.md#dec16)）。

## 跑分（Geekbench 7 历史最高，同一台 Yoga Slim 7x 32 GB）

| 项目 | macOS 27.3（本项目） | Windows 11（同机） | 对比 |
| --- | ---: | ---: | ---: |
| CPU 单核 | **2,219** | 2,119 | +4.7% |
| CPU 多核 | **16,025** | 14,967 | +7.1% |
| GPU Metal（纯 GPU，不含 NPU） | **20,999** | — | 约为同机 Win11 GPU 得分的 1.3 倍 |
| GPU Metal（Hexagon NPU 协同，`NM_V2_NPU_OFFLOAD=1`） | **22,418** | — | 较基线 `20,931` 提升 +7.10%（可选开关） |
| GPU OpenCL（纯 GPU） | **15,984** | 15,910 | 100.5% |

流畅度：在 Safari 起始页拖动带毛玻璃效果的窗口，平均 **90.02 FPS**，1% low 87.58 FPS，0% 的帧超过 16 ms。同时启动地图和照片时拖窗平均 **86.35 FPS**。GPU 显存带宽 **97 GB/s**，CPU 内存带宽 **115 GB/s**（与 Win11 持平）。测试方法和逐版本优化见[跑分与优化](docs/zh-CN/benchmarks.md)。

## 硬件支持

| 功能 | 状态 | 说明 |
| --- | :---: | --- |
| Oryon CPU（3 簇 12 核） | ✅ | 全核 SMP，按簇调频，TSENS 温控 |
| Adreno X1-85 GPU | ✅ | 原生 Metal 桌面合成，OpenCL 计算，可选 [Photos XR / Color LCD 兼容补丁](tools/stage4-native-metal/photos/README.md)（`X1E_PHOTOS_XR=1`，默认关闭；已修复“所有照片/月/年”三视图缩略图） |
| 内置 OLED 2944×1840 | ✅ | 60 / 90 Hz，9 档 HiDPI，原彩显示，自动亮度 HID；26C62 上 SNS/ALS 流需先完成 #31 + ALS 探针测试才启用（见下方说明） |
| NVMe SSD / APFS | ✅ | 从内置 SSD 启动，APFS 读写，带 LBA 写保护白名单 |
| 键盘 / 触控板 / 触摸屏 | ✅ | 原生多指手势，触屏绑定内置显示器 |
| USB（xHCI） | ✅ | USB 2/3 外设 |
| Wi-Fi（WCN7850） | ✅ | WPA2 / WPA3，菜单栏选网，开机自动连接 |
| 蓝牙 | 🟡 | 经典耳机/鼠标已验证；BLE VSC 0xFCE9 701 修复已合入 26C62 候选构建，待真机验证（#40） |
| 隔空投送 | 🟡 | 参考构建可用；26C62 用户实测失败（AWDL/BLE，#33/#40），修复已暂存待真机验证 |
| 扬声器 / 麦克风 | ✅ | 四扬声器外放，内置麦克风录音 |
| 电池 | 🟡 | 电量、循环、健康度、最大容量和 PowerLog 记录正常；2026-12-21 部署的新 KC 包含带符号电流/EMA 回退；新 KC 拔电平均 −3.07 A、剩余时间 137–195 分钟有效，充电 +1.81…+2.00 A（+16.74 W）、容量与充满时间上升，低电量 CPU/GPU 上限已验证；满电 `TimeRemaining=0`/`FullyCharged=Yes`（远程 #43 仍开放） |
| OV02C10 前置摄像头 | 🟡 | 可选驱动和 CMIO 扩展；`X1E Camera.app` 直连录像与隐私开关已验证。`X1E Camera` 扩展已是 `[activated enabled]`；`X1E FaceTime HD Camera` 已枚举，CMIO 抓帧与 Photo Booth 预览干净；腾讯会议可选到并显示该相机，但预览出现不规则白色块渲染缺陷（未解决，不宣称修复） |
| YogaStatus 状态栏（可选） | ✅ | 从 OPP `userland/menubar` 移植的 profile 驱动 `YogaStatus.app`（BSD-2-Clause-Patent）：显示 CPU 三簇、内存、网络、电池、GPU 频率/温度、90 Hz 刷新率与亮度；省略无硬件 boot-switch/旋转控制；真机快照已验证，登录项已暂存 |
| [Hexagon NPU](docs/zh-CN/npu.md) | 🔧 | 实况文本 K1B `630 ms`、Super Resolution 整图卸载快 `2.4x`、Face Tracking VTCM 分块 `21.6 ms`，开启 `NM_V2_NPU_OFFLOAD=1` 时 Geekbench 7 Metal 达 **22,418** |
| 4K 视频硬件加速 | 🟡 | 硬件 H.264/HEVC 编码与常规解码可用；4K HEVC 半虚拟化解码仍失败（`decOpen failed`，#41）；`x1e-vtpv-dec-disabled` 软件回退开关切换已实测，不宣称硬件 4K HEVC 已修复 |
| 外接显示器（USB-C DP） | 🟡 | CYS 2560×1600@144 三口已实测；通用 EDID 模式（SAC DM72u 3840×2160）、外接 head 几何/取帧、宽高比适配回退与光标映射已进入已部署 26C62 KC；SAC DM72u 4K 镜像画面、`X1EExternalFetch=Yes`/外接 flips 增长/fallback 0、双独立屏扩展、镜像↔扩展切换、点击测试与热插拔恢复均已物理验证（远程 #36/#39 仍开放） |
| 一线通触控显示器 | ✅ | 一根 USB-C 线同时传画面、触控和 USB，触控绑定外屏，最多 10 指（实测 CYS 2560×1600 触控屏） |
| 雷电 / USB4 隧道 | 🔧 | 实验性独立构建（尚未合入日用 KC）：三口 Host Router 冷启与系统信息枚举、CL0 稳定建链、与 MacBook Pro 双向 XDomain 发现及 ThunderboltIP 雷电网桥 `en5`（双向 `ping` 0% 丢包，Yoga→Mac **3.189 Gbps**）；RX 4096 B TSO 分片、x2 20G、PCIe/USB3/DP 隧道与热插拔开发中 |
| 睡眠与唤醒 | ⏳ | 待验证 |
| iPhone 镜像 / 随航 / 接力 | ⏳ | 待验证 |

✅ 已在实机验证 · 🟡 有条件验证或修复已暂存待真机验证 · 🔧 调试中 · ⏳ 待验证。目前只在 Yoga Slim 7x（83ED，32 GB）上验证过，其他骁龙 X 机型尚未确认兼容。

**26C62 实测说明（2026-12-21）：** 干净集成分支通过 31 项 host tests 并构建出集成 26C62 KC/ADT。**新 KC/ADT 与 CMIO 维护 TOML 已于 2026-12-21 UTC 经用户批准的 Ubuntu Live 会话部署并启动**（全量 ESP 备份、读回哈希、`BootOrder`/`BootNext` 未改、3 次正常重启）。低电量模式 CPU/GPU 上限、AC 满电电池字段与新 KC 配对的 NativeMetal bundle `0a65110c…`（`gl_mipmap_test`，旧备份 `c4b488cb…`）已直接验证，Photos `CAMetalLayer setPixelFormat` 已修（用户确认相片正常）；Weather 15:51 的 `CAMetalLayer setPixelFormat` 崩溃已由 bundle `1f1e5289…` 的 Weather XR 策略修复（进程/窗口存活，画面待目视确认）。#41 4K HEVC 解码仍为 `decOk=0` / VT-DS `-12903`；#31/#32/#33 上游修复后仍有 ALS `ambient_light:0`、早期时钟 Dec 2、AWDL/IPv4 残余；#42 离线修复已测但 live Preboot 未改；CMIO 扩展已安装为 `[activated waiting for user]`（待用户点击）；PR #29 睡眠保持禁用（`x1e_sleep_enable=0`）；USB4 继续保持 opt-in/仅 26C60。SAC DM72u 4K 外接、拔电/充电、CMIO 启用及其它物理验收仍为 **PENDING_USER**；证据位于 `local-recovery/26c62/next-goal/` 与 [install.md](docs/zh-CN/install.md#9-免重装更新与版本升级)。

**晚间真机验证更新（2026-12-21 UTC，同一已部署 KC/TOML）：** SAC DM72u 4K 镜像画面正常；外接 head 报告 `X1EExternalFetch=Yes`、flips/swaps 单调增长（6117→31435）、fallback 0/skips 0、cursor 561→26246，10–15 分钟 WindowServer 光标/type-11 错误为 0。Quartz 扩展模式得到两个独立显示器（DM72u 3840×2160@60 + Color LCD 2944×1840@90）；两轮镜像↔扩展切换与双屏点击测试通过（`ALL_DISPLAYS_CLICKED windows=2 distinct=2`），恢复镜像并完成热插拔恢复。电池放电平均 −3072 mA（raw 容量 −62 mAh、剩余 137–195 分钟）；充电平均 +1910 mA（+16.739 W、容量 8252→8264、充满时间 18→19 分钟）；扩展坞+充电下低电量上限（`2515200 kHz`/`gpuMaxOpp=2`）再次验证并恢复。CMIO 扩展经维护启动 `lp-sip0=2051` + 系统设置开关变为 `[activated enabled]`，默认 `2050` 重启保持；`X1E FaceTime HD Camera` 已枚举，TCC 授权后的 CMIO 应用抓到干净 1920×1080 帧（`phase7c-cmio-gui.png`），Photo Booth 预览干净。腾讯会议 3.50.0 在 TCC 允许后可选用并显示相机，但预览闪烁不规则白色块（`phase7c-tencent-stripes-screenshot.png`）——仅腾讯渲染/GPU 路径出现，**未修复**。新 KC+bundle 的 `gl_mipmap_test` 返回 `GL_MIPMAP_OK`；ALS/FastRPC 仍 `ambient_light:0`/`reports=0`/缺 `oemconfig.so`；#41 仍 `dec=4 decOk=0`；Photos（13，`CAMetalLayer setPixelFormat`）、Weather（7，VFX/Swift）与 cryptexd（33，live Preboot 未改）仍未解决。仍延后：3 次正常关机/`shutdown_stall`、AirPods/AirDrop/AWDL/IPv4 物理、live Preboot 修复（需单独批准）、USB/dock 除显示热插拔、远程 GitHub 更新。证据：`local-recovery/26c62/next-goal/phase7c-physical-results.md`。

## 快速开始

完整步骤见 **[安装教程](docs/zh-CN/install.md)**。大致流程如下：

1. 在 Yoga 上保留 Windows，安装一个 aarch64 Linux，用来构建和部署。
2. 备份 ESP 和分区表：`sudo tools/backup-boot.sh`。
3. 腾出约 100 GB 空间，新建 APFS 分区和 iSC 分区。
4. 用 [macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM) 从你自己下载的 macOS 27.3 IPSW 生成内核缓存和系统盘，再写入新分区。
5. 为本机生成**独立的**序列号和磁盘配置：`tools/gen-identity.py`、`sudo tools/detect-disk-layout.py --write`。
6. 构建引导器和内核：`tools/build-unixnu-efi.sh`、`tools/stage1-kc/build-kc-x1e.sh`。
7. 部署到 ESP，并设置一次性启动项：`sudo tools/deploy-esp.sh`，然后重启。

> [!IMPORTANT]
> 每台机器必须用 `tools/gen-identity.py` 生成自己的序列号、MLB 和 MAC。不要复制别人的 `config/machine.env`，也不要把自己的提交到仓库（`.gitignore` 已经排除了这个文件）。

## 仓库结构

| 路径 | 内容 |
| --- | --- |
| [patches/xnu-x1e/](patches/xnu-x1e/) | xnu-12377 内核补丁（SMP、控制台、PSCI、内存布局、macOS 27 适配、睡眠等） |
| [patches/efi/](patches/efi/) | DarwinBoot 补丁（8 GiB 内存窗口、EBS 诊断） |
| [patches/drivers/](patches/drivers/) | 上游驱动补丁（16 CPU、RTC 时钟、Ath12kWifi 完整改动） |
| [tools/stage1-kc/](tools/stage1-kc/) | **原生 kext 源码**与 Kernel Collection 构建脚本 |
| [tools/stage1-kernel/](tools/stage1-kernel/) | XNU 内核构建、Apple 设备树（ADT）生成 |
| [tools/stage4-native-metal/](tools/stage4-native-metal/) | Adreno X1-85 原生 Metal 插件（`v59`）的完整补丁与构建脚本 |
| [tools/stage5-wifi/](tools/stage5-wifi/)、[tools/stage5-bt/](tools/stage5-bt/) | Wi-Fi / 蓝牙用户态组件 |
| [tools/perf-suite/](tools/perf-suite/)、[tools/frame-pacing/](tools/frame-pacing/) | 跑分与流畅度测试套件（提交 PR 时必须用） |
| [config/](config/) | 引导菜单模板、本机配置模板 |
| [docs/](docs/) | 三语文档 |

## 参与贡献

欢迎提交 PR。**每个 PR 都必须附上跑分和优化前后的对比数据**，否则不会被合并。详见 [CONTRIBUTING.md](CONTRIBUTING.md)。

## 致谢

本项目站在这些社区项目的肩膀上（按字母排序）：[UniXNU](https://github.com/UniXNU)（引导、DarwinBoot、驱动框架）、[Snapintosh](https://github.com/Snapintosh)（X2 Elite、SnapI2CHID）、[macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM)（k27 内核与 KC 工具链）、[xnulinux](https://github.com/AFK-surf/xnulinux)、[lenzhang/UniXNU-xiaomipad8pro](https://github.com/lenzhang/UniXNU-xiaomipad8pro)、[yzddmr6](https://github.com/yzddmr6)、[CyberK1911](https://github.com/CyberK1911)、[mccding](https://github.com/mccding)、[Mesa](https://gitlab.freedesktop.org/mesa/mesa)，以及 Apple 开源的 [XNU](https://github.com/apple-oss-distributions/xnu)。完整列表见 [tools/fetch-refs.sh](tools/fetch-refs.sh)。

## 许可证

本项目原创代码以 [MIT 许可证](LICENSE) 发布，第三方代码说明见 [NOTICE](NOTICE)。各源文件以文件头标注的许可证为准。改写自第三方的代码保留原作者版权头（MIT / BSD / APSL）。GPL 组件（如 Ath12k Wi-Fi）作为独立组件构建，保持原许可证。本仓库不包含任何 Apple、高通或联想的二进制文件。
