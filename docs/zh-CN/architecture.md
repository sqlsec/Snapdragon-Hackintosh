# 工作原理

**简体中文** · [繁體中文](../zh-TW/architecture.md) · [English](../en/architecture.md)

## 启动链

```
按下电源
  └─ 原厂 Insyde UEFI（Gunyah 虚拟机监控器占据 EL2）
       └─ UniXNU.efi           引导菜单，读取 EFI/UniXNU/unixnu.toml
            └─ DarwinBoot.efi  相当于 iBoot：加载 KC、ADT、信任缓存和固件 addon，ExitBootServices
                 └─ XNU（EL1） xnu-12377 + patches/xnu-x1e，三簇 SMP（默认 12 核；可选 10 核 X1P-64-100 配置）
                      └─ 原生 kext + macOS 27.2 / 27.3 自带 kext → launchd → WindowServer → 桌面
```

- **不替换 Gunyah**：XNU 和 Windows、Linux 一样运行在 EL1。看门狗、DSP 启动、部分 SMMU 由 Gunyah 或 TrustZone 处理，驱动通过 SCM / PAS 调用使用这些服务。
- **DarwinBoot 内存窗口**（[问题 #4](https://github.com/sqlsec/Snapdragon-Hackintosh/issues/4)）：ADT 请求 8 GiB。连续空闲区至少有 8.5 GiB 时，优先在高端按内核偏移对齐，顶部留 256 MiB 给 DXE。分配失败回退到原低地址。0035 仅接管窗口下方的合格页。83ED 32 GB 历史实测接管 5,701,120 页，拒绝 0 页，`hw.memsize_usable` 为 31,941,722,112 字节。
- **ADT**：由 `tools/stage1-kernel/build_x1e_adt.py` 生成，包含 CPU 拓扑、GIC、PSCI、机型身份（Mac17,11），以及从 `config/machine.env` 读取的序列号和卷 UUID。默认 `--soc x1e80100-83ed` 为 12 核 / 32 GiB；`--soc x1p-64-100-16g` 为 10 核 4+3+3 / 16 GiB 的可选配置。CPU 调频的利用率分簇取样和 `x1e-memlat` 的 SCMI 掩码在运行时通过 `ml_get_cpu_number()` 探测拓扑，失败时回退 12 核默认。
- 默认 `legacy` 使用 27.2（26B123）vma2 驱动搭配 27.3 系统盘。实验配置 `26C62` 使用同版 27.3 驱动，`26C62-control` 用 27.2 驱动做对照。

## 内核补丁（`patches/xnu-x1e/`）

基线是 macOS-DroidVM 的 k27 树（xnu-12377，提交 `2681bf7`），按 `series` 顺序打补丁。主要内容：

| 范围 | 补丁 |
| --- | --- |
| CPU 启动与 SMP | 0001（16 CPU、Aff2 三簇）、0008、0031（缓存几何）、0032（SSBS） |
| 控制台与诊断 | 0003、0004、0011–0014、0018、0019（NVMe 日志环） |
| 内存 | 0005、0027（16K 用户 VA 对齐）、0035（DRAM 外区域、48 位页表） |
| macOS 27 兼容 | 0015、0016、0017、0022、0030、0036、0039、0040 (ANE)、0041 (26C60/26C62)、0042 (VOLFS)、0043 (no-assert)、0044 (mockfs=24) |
| 电源 | 0002、0020（复位跟踪）、0028、0029（启动挂起看门狗）、0038（S2Idle） |
| 性能 | 0024（UI 关键线程组）、0025（热路径缓存与 idle）、0033、0037 |

## 原生驱动（`tools/stage1-kc/`）

全部是净室编写：Linux、Windows 驱动和 ACPI 表只当作规格参考，不复制代码。

| 目录 | 驱动 | 功能 |
| --- | --- | --- |
| `native-nvme/` | X1ENVMeBlock | NVMe 块设备、GPT 写入白名单、内核日志环、APFS 在线扩容 |
| `native-display/` | X1EGopDisplay | DPU 扫描输出、90 Hz、HiDPI、PCC 色彩、10 bit、背光、环境光、电池、CPU 调频、内存调频、Type-C DP |
| `native-gpu/` | X1EAdreno* | Adreno X1-85：GMU、CP 环、页表、抢占、DCVS、slumber、UBWC 扫描输出 |
| `native-input/` | X1EI2CHID | GENI I²C + HID：键盘、精确式触控板、Goodix 触摸屏（基于 Snapintosh SnapI2CHID，MIT） |
| `native-usb/` | X1EUsbXhci | DWC3 xHCI |
| `native-wifi/` | X1EWifi | WCN7850 Wi-Fi（独立构建的 GPL Ath12k 组件）、Apple80211 接口、AWDL（隔空投送） |
| `native-bt/` | X1EBluetooth | GENI UART + QCA 蓝牙、`/dev/cu.BLTH`、H4 |
| `native-audio/` | X1EAudio | ADSP AudioReach、SoundWire，以及配套的 CoreAudio HAL 插件 |
| `native-video/` | X1EVpu33 | Iris VPU 3.3 硬件编解码 + VideoToolbox 守护进程 |
| `native-camera/` | X1ECamera | OV02C10 / CAMSS → `tools/stage5-camera/` (ISP, CMIO) |
| `native-cdsp/` | X1ECdspNpu | Hexagon v73 / FastRPC → `tools/cdsp-npu/` (HMX, `x1e-npud`, `x1e-aned`) |
| `native-aes/` | X1ESoftwareAES、X1EEAN | AES 与平台替身 |
| `native-usb4/` | X1EUsb4 | 三口 USB4 主机路由器、外置 NVMe 的 PCIe 隧道、XDomain 发现、ThunderboltIP 网桥与系统信息面板 |

GPU 用户态是 Metal 插件 `NativeAdrenoMetalV2.bundle`，基于 UniXNU/NativeMetal（MIT）和 Mesa 编译器，补丁见 `tools/stage4-native-metal/`（可选的 `X1E_PHOTOS_XR=1` 照片 / Color LCD XR 兼容模块见 `tools/stage4-native-metal/photos/`）。WindowServer 的 Apple 私有两平面 YCbCr/P010 IOSurface 格式由固定版本的 `nm_ycbcr_2p_metallib.h` GPU pass 转换为 RGB（位于 `tools/stage4-native-metal/ycbcr/`，移植自 deanu/NativeMetal-A830；来源仓库无 LICENSE 文件，头文件本身无 SPDX 标记），因此在声明 Apple1–Apple3 GPU family 后，动态航拍壁纸仍保持正确颜色。系统 `RenderBox` 框架为 YogaStatus 与登录窗口申请的私有格式 550（`RGB10A8_2P_XR10`）仍被拒绝；Y4 实测背景模糊、圆角与透明度无可辨可见差异，因此不新增 `RGBA16Float` 替代。

### USB4、雷电网桥和 DisplayPort 共用端口

**驱动设计**　USB4 默认关闭（`X1E_USB4=0`）。Type-C 控制器分别报告各端口协商出的模式。`X1EUsb4` 只接管正在使用 USB4 的端口，并保存 PHY 和侧带引脚配置。换接 DP Alt Mode 显示器时，驱动关闭 USB4、还原配置、释放端口。关闭 PHY 前先按住 MISC 复位，使控制器能再次启动。

- **外接显示器**　`X1ETypecDp.h` 读取显示器 EDID，在链路带宽范围内选择时序，逐段训练 DisplayPort 链路。左下口用过显示器后，如果首次 USB4 Gen3 协商停在 `CLd`，驱动会确认端口空闲、线缆和时钟有效，再复位一次 PS8830 信号重定时器。左上和右侧沿用常规协商。
- **存储**　对实测的 ASM246x 硬盘盒，`X1EUsb4UsbHold` 在 Type-C 协商期间暂时占用 USB 存储接口。USB4 驱动枚举下游路由器，建立 PCIe 隧道，通过 `X1EUsb4NvmeBlock` 注册外置 SSD。若断链引发 Wi-Fi 固件恢复，独立的 Wi-Fi 组件会保护 DMA 分配元数据并延后 AWDL 操作。
- **网络**　XDomain 发现对端及其网络服务。ThunderboltIP 协商端到端流控，发送分片的默认有效载荷为 2032 字节。

**实测范围**　Yoga Slim 7x 可以在不同端口同时使用直连 BOE 显示器和 USB4 硬盘盒。USB4 显示隧道、USB3 隧道、USB3 与双通道 DP 共用的扩展坞、DSC 压缩均暂未支持。3840×2400 120 Hz 走 HBR3 四通道，不压缩，每通道 6 位色。[安装](install.md#usb4) · [实测](benchmarks.md#dec23)

项目更新使用确定性 tar 映像 + JSON 清单，宿主 CLI `tools/x1e-update.py` 只对已挂载目标树规划/应用，逐文件校验 SHA-256，保留备份并支持 `.x1e-prev` 回滚，同时拒绝 Data 前缀。System/Preboot 跨版本只支持离线根目录（Tart VM 或磁盘映像）并做更新前后 Data 指纹对比；macOS 的 `msdos` 写入 ESP 可能失败，应从 Ubuntu Live 执行。trust-cache 模块由扫描生成并在部署前验证；Preboot 的 `com.apple.security.cryptexd` 状态目录可离线检查/修复（#42）。

## 26C62 状态快照（2026-12-21）

- 干净集成分支通过 31 项 host tests；集成 26C62 KC `1955b26e…`/ADT `0158707a…` 与 CMIO 维护 TOML `e124835c…` **已于 2026-12-21 UTC 经一次获准 Ubuntu Live 会话部署并启动**（全量 ESP 备份拉回/校验、读回哈希、`BootOrder`/`BootNext` 未改、多次正常重启）。仍延后：3 次正常关机、AirPods/AirDrop/AWDL/IPv4、live Preboot 修复（需单独批准）、USB/dock 其余物理、远程 GitHub 更新。
- 外接 DM72u 4K 物理验证：镜像视觉正常、`X1EExternalFetch=Yes`、外接 flips/swaps 持续增长、外接 fallback 0；Quartz 扩展模式得到独立 DM72u 3840×2160@60 + Color LCD 2944×1840@90，镜像↔扩展两轮、双屏点击测试（`ALL_DISPLAYS_CLICKED windows=2 distinct=2`）与热插拔恢复通过。电池放电平均 −3072 mA/剩余时间有效，充电 +1910 mA（+16.739 W）/容量与充满时间上升，扩展坞+充电下低电量上限再次验证；完整证据 `phase7c-physical-results.md`。
- 重建的 NativeMetal bundle（`0a65110c…`，旧备份 `c4b488cb…`）已与新 KC 配对并通过 `gl_mipmap_test`；Photos `CAMetalLayer setPixelFormat` 已修（用户确认相片正常）；Weather 15:51 的 `CAMetalLayer setPixelFormat` 崩溃已由 bundle `1f1e5289…` 的 Weather XR 策略修复（进程/窗口存活，画面待目视确认）。#41 4K HEVC 解码仍为 `decOk=0` / VT-DS `-12903`；`x1e-vtpv-dec-disabled` 软件回退开关切换已实测。
- 上游 #31–#33 修复已采纳，但真机探针仍有 ALS `ambient_light:0`/`reports=0`、早期时钟 `Dec 2`、AWDL/IPv4 残余；新 ADT/KC 已出现 `IORTC`/platform-name；#42 `repair-preboot` 仅在离线根目录验证，未写 live Preboot；CMIO 维护启动 `lp-sip0=2051` + 用户系统设置开关已使扩展 `[activated enabled]`（默认 `2050` 重启保持）；X1E FaceTime HD Camera 已枚举、CMIO 抓帧与 Photo Booth 干净，但腾讯会议预览白块仅出现在腾讯渲染/GPU 路径，未解决；PR #29 睡眠保持禁用（`x1e_sleep_enable=0`）；USB4 默认关闭，可选 U1 构建接受 26C60/26C62（`X1E_USB4=0`，显式 `x1e-usb4=7`）。
- 安全边界：ESP 部署仅在明确批准、全量备份与回滚保障下执行；后续 live Preboot/固件/BootOrder 写入仍需明确批准；更新/信任工具已做 dry-run/SHA-256/回滚测试；不宣称 Sealed/SSV/FileVault/在线 OTA/SEP。
- 视频状态字段：`debug.x1e_vpu_status` 中 `dec` 是硬件解码帧数，`decOk` 是 VPU D0 自检标记（不是解码成功次数或故障判据）。
- **2026-12-21 night-goal 增量：** PR #47（CDSP 共享 MXC）与 PR #55（增量更新器由 `tools/update.py` 实现，`tools/x1e-update.py` 保留扩展工具并委托增量命令）已合入集成分支并通过 host tests；PR #47 的 KC 仅 staging，待用户部署。CMIO 0.2 增加 BT.709 420v、24 缓冲 Metal 兼容池与单调 PTS；host/真机探针通过，但已激活的系统扩展仍为 0.1，直到用户通过 `macos-cmio` 维护启动启用。NativeMetal bundle `724c1f76…2790d`（XR + OPP Apple1..3 家族策略）已安装，探针显示 Apple1–3 为真、Apple4+/Metal3 为假、`gl_mipmap_test` OK；Photos/Weather GUI 复测仍 `PENDING_USER`。`YogaStatus.app`（`0c3b90e615`/`af4e7427ac`，已安装二进制 `80aad1f0…486f`）由 `boards/yoga-83ed/status-profile.json5` 驱动，host 测试、真机快照与回滚均已验证；无 boot-switch/旋转控制，不修改 Dynamic Island/圆角文件。残余只读取证：ALS 因缺少 `/private/var/firmware/.../sensors` 目录而阻塞（`oemconfig.so` miss、`reports=0`）；#42 live Preboot 只读且缺 `com.apple.security.cryptexd`（离线修复通过）；#41 仍 `dec=2 decOk=0`；`x1e_sleep_enable=0` 未改。

- **2026-12-23 YCbCr/视频收尾结果：** 双平面 540/543 直接读原图（通道序 swizzle + `chroma_linear=1`，不做转换拷贝）在 YOGA 子集探针 `58 PASS / 0 FAIL / 6 KNOWN_DIFF`（`read()` 最近邻已知限制）通过，`photos/test.sh` 通过；WindowServer 路径保持 PR #75（`121 PASS / 7` 个既有 505 精度差）。Y1/Y3 实测真实进程 500/505 使用为 0，只保留每进程/格式 bind 日志（UX-37 `KNOWN-LIMIT`）。Y4 确认 550 调用者是系统私有框架 `RenderBox`；同版 Apple/YOGA YogaStatus 快照与实屏、用户 YOGA YogaStatus 截图和登录窗口照片、宿主强制拒绝 550 对照均未见背景模糊/圆角/透明度差异，因此 550 保持拒绝（UX-38 `KNOWN-LIMIT`，不新增 `RGBA16Float` 替代）。Y5 修正空闲 `dfin` 的 `FinishDelayedFrames -12903` 与 `decOk=0` 诊断误报；4K HEVC 90 帧硬解 `err=0 drop=0`。Y6 最终 bundle `643a5b3e…` 与 daemon `5520e043…` 已安装并通过签名/哈希校验；宿主测试 40/40、`gl_mipmap_test` `GL_MIPMAP_OK`、像素回归在 `NATIVE_METAL_SINGLE_SAMPLE=0` 下 21/21（默认单采样存在文档记录的 `04_msaa4_resolve` 差异）、完整 YCbCr 探针 `58 PASS / 73 FAIL / 6 KNOWN_DIFF`（失败项为未实现 500/505、550 拒绝、既有 240/241 差异）；重启后用户确认动态壁纸、锁屏、登录界面、壁纸选择器、照片、相机、Safari 视频正常，且无崩溃报告引用最终 bundle UUID；天气已知崩溃不在本轮范围。

## DVFS R0/R1 诊断与保护（2026-12-25）

- **R0 诊断。** `tools/perf-suite/dvfs_r0_tsv.py` 与 `tools/perf-suite/dvfs-r0-parse.py` 离线解析严格 11 列 Phase-0 TSV，仅输出匿名统计。空值、重复键、非整数、计数回退、时间倒序、断档和无效 `display` 字段逐项标记；计数只在同代相邻有效行间差分，无效行不可跨行、缺失计数不填零、重复键不参与差分，`display` 空值绝不填零。锁屏状态不由进程列推断，只来自显式时间输入（未提供则为未知）；全窗增量与可选锁屏子段统计分离，锁屏不等于重启/换代。采集元数据按 run ID 保存开始/结束单调时钟、墙钟、启动代次、各读数时间与错误码，禁止记录完整命令行、路径和设备标识。主机测试包含合成 S1 无效显示、S2 显式锁屏子段、S3 `Changes +16 / WakeBoosts +8` 回归。
- **驻留与快照。** `X1EDvfsTelemetry.h` 提供定长单写者驻留账本（awake/sleep/首次未知/失败未知；仅按上一成功请求累计 CPU 各域档位与 GPU OPP/BW 驻留，无投票不计成功，首个失败仍属首次未知；主机测试校验 `sum(residency)+unknown=awake`）和带每槽读者计数的双缓冲快照（带版本、长度、序号、时间、丢样数，读者复制前先钉住槽位，不会读到正在写的非原子对象；每秒快照公开各档驻留与 BW 原因重叠/边际时间）。CPU 调速器与 GMU DCVS 线程最多每秒发布一次；热路径不打印、不分配、不每 tick 发布 IORegistry。新增只读节点 `debug.x1e_tsens_cached`（不碰 TSENS MMIO/锁）及 `debug.x1e_dvfs_diag` / `debug.x1e_gpu_diag`，保持旧 sysctl 格式与 `X1EPlatformShared` 共享 ABI 不变；旧 `debug.x1e_tsens` 与 `debug.x1e_tsens_max_mc` 也只读同一缓存、不再重采样，无效值输出 `NA` / `-100000`。
- **R1a 协议纠错。** `X1EPerfProtocol.h` 无 I/O 解码 SCMI Performance 响应并复制为自有负载（测试清单永久启用 ASan `-fsanitize-address-use-after-return=always`）：校验协议/消息/token 回显头、状态、声明长度对齐、接收容量（超容量显式报错，不再静默截断到 32 字）、返回数/剩余数、累计容量、分页前进与总量一致、重复 key、零分母、旧版 sustained 比例换算及未知 `LEVEL_GET`。上报域数大于 3 时只逐项验证前 3 域。诊断探测使用 `DESCRIBE_LEVELS`（0x04）与严格只读白名单，永不发送 `LIMITS_SET`（0x05）或 `LEVEL_SET`（0x07）；候选表与全局 min/max/ready/当前缓存隔离，改由独立旧 GET 基线（禁止 0x05 枚举）仅对成功请求更新缓存，任何探测失败不影响既有保护。SET 接管、启动上限与 LPM 保持不动，待三域 GET 可逆映射单独验证后再审。
- **R1b 保护优先于策略。** 单一 TSENS 采样定时器（在实际驱动启动时独立于 CPU governor 初始化一次，休眠 cancel/drain，唤醒先重采再开放 boost）驱动 `X1EProtection.h`。保留既有 95°C 迟滞（`94→95→100→96→91→90°C ⇒ 0→1→2→1→1→0`）；有效/部分失效/逐域超时/过期严格区分，失效不放宽已有上限且禁止新 boost，持续异常进入保守档（CPU 1 档 / GPU OPP 2）、告警并停止试验。每次 cap 收紧即使在无负载样本或停 gov（`gov=0` 直接强制降档）时也唤醒 CPU 执行者并触发 GPU DCVS 唤醒钩子；CPU/GPU 各发送路径逐域重读温控/LPM/硬件上限取最小值，cap 下降跳过 hold，发送途中代次变化立即重算。LPM 只按既有保护状态重算上限、不采样 TSENS；锁/定时器/call 分配失败进入保守 fail-safe。GPU 发送后以实际裁剪并被 ACK 的档位更新 `cur` 与统计，失败不伪造成功，连续失败与暂停状态通过 `debug.x1e_gpu_diag` 可见。
- **R0/R1 后续诊断。** `debug.x1e_dvfs_diag` 现输出快照头（版本、长度、时间、丢样）、逐簇 `maxU`/`sumU`/`n`、全局和、最忙前二簇、tick 间隔、帧增量、动画 streak、HID/I/O 年龄、实际采样有效核掩码（与拓扑物理掩码分开）、基础需求与 UI/输入和 I/O 地板的分解及命中原因位图、hold/down 后的最终请求，以及按实际发送结果记录的逐域 SET 返回码/最后成功档位（不再使用全局 rc）。`debug.x1e_gpu_diag` 输出其快照头及名义/旧/新/最小/最终 BW 票。逐档 CPU 驻留数组放在独立的只读节点 `debug.x1e_dvfs_cpu_res`，使主诊断输出保持在栈缓冲预算内。双缓冲快照显式编码“尚未发布”，未发布单元不会读作有效快照；读者 pin/复查与写者读者检查/发布使用 acquire/release 原子同步，发布不再额外复制到栈。BW 边际剔除时间按 `max(名义票, 下限)` 比较，名义 BW 为 8 时额外地板边际必为 0；超过 500 ms 的陈旧 CPU 峰值不再触发 BW8（不清零共享值）。无有效保护时不发送 swap 地板/boost。零数据字 `LEVEL_GET` 显式失败；探测或 MEMLAT 锁创建失败时不再裸发邮箱访问。主机测试已覆盖上述情形。
- **验证边界。** 本轮仅运行主机测试（含既有 `cpugov-topo`、`lowpower-policy`、`memlat` 与 GPU 策略回归）；未执行 KC 构建、真机启动、部署、ESP/固件写入或实机热/功耗测量。0037 新增导出与 kext 接线仅完成源码审阅，需获批诊断构建与真机验证；不宣称能耗或温升改善。
- **KC 布局预留（构建期）。** `tools/stage1-kc/kc_layout_x1e.py` 对除 `X1E_KC_PROFILE=26C62`、`KERNEL_CONFIG=DEVELOPMENT`（未设置时的默认值）且 `X1E_USB4=1` 之外的所有构建，保持 DroidVM `kc27-layout.py` 输出逐字节不变。只有该目标构建会把空的 `__PRELINK_DATA` 标记从预留的 `__BOOTDATA` 末端下移 `X1E_KC_PRELINK_BORROW_PAGES` 页（默认 2 页；必须为 1 到可用 margin 页数，当前 4 页），让 native kext 的 `__DATA` 使用增长预留的一小部分，同时保持 `__PRELINK_INFO` 及其余空段标记原地址不变（`__PRELINK_INFO` 仍在 `reserved_end + 0x4000`）。纯函数会拒绝未对齐地址/大小、非正大小、margin 不足以及未知或已被移动的布局（仅幂等接受自身输出）；主机测试覆盖非目标不变、异常布局、边界与重复生成。该布局尚未在真机验证。

## 2026-12-28 基线更新

- **外接显示睡眠保护与 GWDT**：`X1EExternalDisplay` 报告外接显示在线时，XNU 0047 保留 DP/HDMI 管线、RPMh DDR/MMNoC/ARC 投票、板上电源与 GPU 状态；`x1e-dp0d` 在唤醒 escort 期间将 `EBUSY` 视为借用所有权。GCC 看门狗使用正确的 control/refresh 寄存器（`0x1C840000`/`0x1C850000`），恢复 WCS/WOR 并运行 180 s 唤醒 escort。`sysctl machdep.x1e_sleep` 提供 `ext=`、`rpmh_skip=`、`wdt=`。2026-12-28 在 26C62 实测：4K60 外接显示下 6 h 08 m Idle Sleep、键盘唤醒、无重启。
- **GPU 空闲 imported-BO 回收与系统睡眠保护**：imported BO 在 fence 完成后取消 pin，空闲 2 s 后清扫（`x1e-gpu-idle-unpin-ms=0` 关闭）；系统睡眠进行中阻止清扫/休眠/时钟门控。IORegistry 计数：`X1EGpuIdleUnpins`、`X1EGpuIdleUnpinMiB`、`X1EGpuSlumberEntries`。
- **26C62 KC 内置 USB 音频**：`AppleUSBAudio` 与 `IOAudioFamily` 已加入 26C62 `X1E_USB4=1` 保留清单（110 项 fileset），USB Audio Class 设备可绑定原生 CoreAudio 驱动；83ED 物理 USB 采集尚待验证。
- **R1c DVFS 诊断/保护**：R1c 源码（遥测、SCMI performance 解码、保护链、KC 布局预留、GPU DCVS 策略、DVFS R0 TSV 工具）已合入 `main`，57 项 host tests 通过。仅合入源码、未部署到真机；当前基线仍是外接显示睡眠保护 KC `2060c71f…`。

## 安全设计

- 内置 NVMe 驱动只接受落在 `[X1E_NVME_SAFE_FIRST, X1E_NVME_SAFE_LAST]` 区间内、并且位于 Apple APFS 或 iSC 分区之内的写入。区间外的写入一律拒绝，找不到符合条件的分区时整块盘保持只读。
- 实验启动只用 `BootNext`，原有的 BootOrder 和回退启动项保持不变。
- 每台机器的身份信息由 `tools/gen-identity.py` 随机生成，仓库里不保存任何真实序列号。
