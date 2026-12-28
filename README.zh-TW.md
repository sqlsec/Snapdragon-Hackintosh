<p align="center">
  <img src="docs/assets/elite-circuit.webp" alt="Snapdragon X Elite" width="100%">
</p>

<h1 align="center">Snapdragon Hackintosh</h1>

<p align="center">
  <b>在驍龍 X Elite 筆電上，從 UEFI 直接開機進入 macOS 27</b><br>
  Lenovo Yoga Slim 7x · X1E-78-100 · 12 核 Oryon · Adreno X1-85 · macOS 27.3（26C62）
</p>

<p align="center">
  <a href="README.md">English</a> · <a href="README.zh-CN.md">简体中文</a> · <b>繁體中文</b>
</p>

<p align="center">
  <a href="https://apple.sqlsec.com/">官網</a> ·
  <a href="docs/zh-TW/install.md">安裝教學</a> ·
  <a href="docs/zh-TW/benchmarks.md">跑分與最佳化</a> ·
  <a href="docs/zh-TW/architecture.md">運作原理</a> ·
  <a href="docs/zh-TW/bringup-pitfalls.md">踩坑記錄</a> ·
  <a href="docs/zh-TW/sleep.md">深度睡眠</a> ·
  <a href="CONTRIBUTING.zh-TW.md">參與貢獻</a>
</p>

---

> [!WARNING]
> 這是實驗性軟體，依現狀提供。安裝可能導致裝置無法開機或資料遺失，請先備份，只在備用機上嘗試。本專案由社群獨立進行，開源、非營利，與 Apple、高通、聯想皆無隸屬關係。專案**不散布**任何 Apple 系統檔案及高通、聯想韌體。

## 這是什麼

Snapdragon Hackintosh 讓 macOS 27 **直接在驍龍 X Elite 筆電上執行**：不用虛擬機，也不借助 Linux 宿主。開機鏈為：

```
原廠 Insyde UEFI → UniXNU 開機選單 → DarwinBoot → XNU（EL1，Gunyah 位於 EL2）+ 原生驅動程式
```

核心以 Apple 開源的 XNU 12377.121.6 為基礎。預設 `legacy` 使用 27.2（26B123）vma2 驅動程式搭配 27.3 系統碟。實驗設定 `26C62` 使用同版 27.3 驅動程式，`26C62-control` 用 27.2 驅動程式作對照。見 [12 月 19 日實機進度](docs/zh-TW/benchmarks.md#dec19)（[12 月 18 日](docs/zh-TW/benchmarks.md#dec18)、[12 月 16 日](docs/zh-TW/benchmarks.md#dec16)）。

## 跑分（Geekbench 7 歷史最高，同一台 Yoga Slim 7x 32 GB）

| 項目 | macOS 27.3（本專案） | Windows 11（同機） | 對比 |
| --- | ---: | ---: | ---: |
| CPU 單核 | **2,219** | 2,119 | +4.7% |
| CPU 多核 | **16,025** | 14,967 | +7.1% |
| GPU Metal（純 GPU，不含 NPU） | **20,999** | — | 約為同機 Win11 GPU 分數的 1.3 倍 |
| GPU Metal（Hexagon NPU 協同，`NM_V2_NPU_OFFLOAD=1`） | **22,418** | — | 較基線 `20,931` 提升 +7.10%（選用開關） |
| GPU OpenCL（純 GPU） | **15,984** | 15,910 | 100.5% |

流暢度：在 Safari 起始頁拖曳帶毛玻璃效果的視窗，平均 **90.02 FPS**，1% low 87.58 FPS，0% 的影格超過 16 ms。同時啟動地圖與照片時拖曳視窗平均 **86.35 FPS**。GPU 顯示記憶體頻寬 **97 GB/s**，CPU 記憶體頻寬 **115 GB/s**（與 Win11 持平）。測試方法與逐版最佳化見[跑分與最佳化](docs/zh-TW/benchmarks.md)。

## 硬體支援

| 功能 | 狀態 | 說明 |
| --- | :---: | --- |
| Oryon CPU（3 叢集 12 核） | ✅ | 全核 SMP，依叢集調頻，TSENS 溫控 |
| Adreno X1-85 GPU | ✅ | 原生 Metal 桌面合成，OpenCL 運算，選用 [Photos XR / Color LCD 相容修補](tools/stage4-native-metal/photos/README.zh-TW.md)（`X1E_PHOTOS_XR=1`，預設關閉；已修復「所有照片/月/年」三視圖縮圖） |
| GPU 閒置 BO 回收 | ✅ | imported BO 在 fence 完成後解除 pin，閒置 2000 ms 後清掃（`x1e-gpu-idle-unpin-ms=0` 關閉）；系統睡眠期間跳過清掃/休眠/門控（`X1EGpuIdleUnpins`、`X1EGpuIdleUnpinMiB`、`X1EGpuSlumberEntries`） |
| 內建 OLED 2944×1840 | ✅ | 60 / 90 Hz，9 段 HiDPI，原彩顯示，自動亮度 HID；26C62 上 SNS/ALS 串流需先完成 #31 + ALS 探針測試才啟用（見下方說明） |
| NVMe SSD / APFS | ✅ | 從內建 SSD 開機，APFS 讀寫，附 LBA 寫入保護白名單 |
| 鍵盤 / 觸控板 / 觸控螢幕 | ✅ | 原生多指手勢，觸控螢幕綁定內建顯示器 |
| USB（xHCI） | ✅ | USB 2/3 周邊 |
| Wi-Fi（WCN7850） | ✅ | WPA2 / WPA3，選單列選擇網路，開機自動連線 |
| 藍牙 | 🟡 | 經典耳機/滑鼠已驗證；BLE VSC 0xFCE9 701 修正已納入 26C62 候選建置，待真機驗證（#40） |
| AirDrop | 🟡 | 參考建置可用；26C62 使用者實測失敗（AWDL/BLE，#33/#40），修正已暫存待真機驗證 |
| 揚聲器 / 麥克風 | ✅ | 四揚聲器外放，內建麥克風錄音 |
| USB 音訊（UAC1/UAC2） | 🟡 | 26C62 KC 已保留 `AppleUSBAudio` + `IOAudioFamily`，USB 音效卡/麥克風可列舉為原生 CoreAudio 裝置；83ED 實體 USB 擷取尚未驗證 |
| 電池 | 🟡 | 電量、循環、健康度、最大容量與 PowerLog 紀錄正常；2026-12-21 部署的新 KC 包含帶符號電流/EMA 回退；新 KC 拔電平均 −3.07 A、剩餘時間 137–195 分鐘有效，充電 +1.81…+2.00 A（+16.74 W）、容量與充滿時間上升，低電量 CPU/GPU 上限已驗證；滿電 `TimeRemaining=0`/`FullyCharged=Yes`（遠端 #43 仍開放） |
| OV02C10 前置相機 | 🟡 | 選配驅動程式和 CMIO 延伸功能；`X1E Camera.app` 直連錄影與隱私開關已驗證。`X1E Camera` 延伸功能已是 `[activated enabled]`；`X1E FaceTime HD Camera` 已列舉，CMIO 抓幀與 Photo Booth 預覽乾淨；騰訊會議可選用並顯示該相機，但預覽出現不規則白色區塊渲染缺陷（未解決，不宣稱修復） |
| YogaStatus 選單列（選用） | ✅ | 從 OPP `userland/menubar` 移植的 profile 驅動 `YogaStatus.app`（BSD-2-Clause-Patent）：顯示 CPU 三叢集、記憶體、網路、電池、GPU 頻率/溫度、90 Hz 重新整理率與亮度；省略無硬體 boot-switch/旋轉控制；實機快照已驗證，登入項目已暫存 |
| [Hexagon NPU](docs/zh-TW/npu.md) | 🔧 | 原況文字 K1B `630 ms`、Super Resolution 整圖卸載快 `2.4x`、Face Tracking VTCM 分塊 `21.6 ms`，開啟 `NM_V2_NPU_OFFLOAD=1` 時 Geekbench 7 Metal 達 **22,418** |
| 4K 影片硬體加速 | 🟡 | 硬體 H.264/HEVC 編碼與一般解碼可用；4K HEVC 半虛擬化解碼仍失敗（`decOpen failed`，#41）；`x1e-vtpv-dec-disabled` 軟體回退開關已實測，不宣稱硬體 4K HEVC 已修復 |
| 外接顯示器（USB-C DP） | ✅ | 三個連接埠均實測 3840×2400 60 Hz 延伸桌面，內建螢幕維持 90 Hz。左上連接埠另外實測了 **3840×2400 120 Hz**。2560×1600 螢幕支援鏡像與延伸、60 / 120 / 144 Hz 切換和 10 種 HiDPI 縮放比例。2-lane HBR2 USB-C 擴充基座（DP→HDMI 橋接晶片）會自動識別，並依顯示器 EDID 選擇 60 Hz 時序延伸（如 2560×1440 60 Hz）。 |
| 一線通觸控顯示器 | ✅ | 一條 USB-C 線同時傳輸畫面、觸控與 USB，觸控綁定外接螢幕，最多 10 指（實測 CYS 2560×1600 觸控螢幕） |
| Thunderbolt / USB4 | 🔧 | 26C60/26C62 選用建置。三埠均實測 **40 Gb/s** NVMe 外接盒（PCIe Gen3 x4），支援熱插拔與同埠換接螢幕。ThunderboltIP 直連 MacBook Pro，單一串流實測 **17.1 Gb/s**。 [安裝](docs/zh-TW/install.md#usb4) · [實測](docs/zh-TW/benchmarks.md#dec23) |
| 睡眠與喚醒 | ✅ | 原生 s2idle Phase A（PSCI/RPMh/PDC）+ GWDT 所有權修正 + 外接顯示睡眠保護（XNU 0047 補丁）：外接 DP/HDMI 在線時保留顯示管線、RPMh 投票、板上電源與 GPU 狀態。2026-12-28 實測：4K60 外接顯示下 **6 h 08 m Idle Sleep**、鍵盤喚醒、未重開機。`debug.x1e_sleep_max=30` 定時自動喚醒測試異常，請勿用於驗收；見[深度睡眠](docs/zh-TW/sleep.md) |
| iPhone 鏡像輸出 / 並行 / 接力 | ⏳ | 待驗證 |
| App Store iOS / iPadOS 應用 | ⏳ | 社群實測可下載安裝，啟動階段因 FairPlay `-42004` 失敗（尚未驗證可用，追蹤於 [#19](https://github.com/sqlsec/Snapdragon-Hackintosh/issues/19)） |

✅ 已在實機驗證 · 🟡 已驗證但有保留條件，或修正已暫存待實機驗證 · 🔧 除錯中 · ⏳ 待驗證。表中結果來自 Yoga Slim 7x（83ED，X1E-78-100，32 GB）。選配設定 `X1E_SOC=x1p-64-100-16g` 適用於 10 核 X1P-64-100，社群實測使用了另含本機修正的建置版本。[安裝教學](docs/zh-TW/install.md) · [社群實測 #59](https://github.com/sqlsec/Snapdragon-Hackintosh/pull/59)

## 快速開始

完整步驟見 **[安裝教學](docs/zh-TW/install.md)**。大致流程如下：

1. 在 Yoga 上保留 Windows，安裝一套 aarch64 Linux，用來建置與部署。
2. 備份 ESP 與分割表：`sudo tools/backup-boot.sh`。
3. 騰出約 100 GB 空間，新增 APFS 分割區與 iSC 分割區。
4. 用 [macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM) 從你自行下載的 macOS 27.3 IPSW 產生核心快取與系統碟，再寫入新分割區。
5. 為本機產生**獨立的**序號與磁碟設定：`tools/gen-identity.py`、`sudo tools/detect-disk-layout.py --write`。
6. 建置開機程式與核心：`tools/build-unixnu-efi.sh`、`tools/stage1-kc/build-kc-x1e.sh`。
7. 部署到 ESP，並設定一次性開機項目：`sudo tools/deploy-esp.sh`，然後重新開機。

> [!IMPORTANT]
> 每台機器都必須用 `tools/gen-identity.py` 產生自己的序號、MLB 與 MAC。不要複製別人的 `config/machine.env`，也不要把自己的提交到儲存庫（`.gitignore` 已排除這個檔案）。

## 儲存庫結構

| 路徑 | 內容 |
| --- | --- |
| [patches/xnu-x1e/](patches/xnu-x1e/) | xnu-12377 核心修補程式（SMP、主控台、PSCI、記憶體配置、macOS 27 適配、睡眠等） |
| [patches/efi/](patches/efi/) | DarwinBoot 修補程式（8 GiB 記憶體視窗、EBS 診斷） |
| [patches/drivers/](patches/drivers/) | 上游驅動程式修補（16 CPU、RTC 時鐘、Ath12kWifi 完整改動） |
| [tools/stage1-kc/](tools/stage1-kc/) | **原生 kext 原始碼**與 Kernel Collection 建置腳本 |
| [tools/stage1-kernel/](tools/stage1-kernel/) | XNU 核心建置、Apple 裝置樹（ADT）產生 |
| [tools/stage4-native-metal/](tools/stage4-native-metal/) | Adreno X1-85 原生 Metal 外掛（`v59`）的完整修補與建置腳本 |
| [tools/stage5-wifi/](tools/stage5-wifi/)、[tools/stage5-bt/](tools/stage5-bt/) | Wi-Fi / 藍牙使用者空間元件 |
| [tools/perf-suite/](tools/perf-suite/)、[tools/frame-pacing/](tools/frame-pacing/) | 跑分與流暢度測試套件（提交 PR 時必須使用） |
| [config/](config/) | 開機選單範本、本機設定範本 |
| [boards/yoga-83ed/](boards/yoga-83ed/) | 板型事實（`board.toml`）與 YogaStatus 設定（`status-profile.json5`） |
| [pins/](pins/) | 固定上游輸入與製品原則 |
| [tests/](tests/) | 宿主測試清單（`host-tests.toml`）與資源 |
| [LICENSES/](LICENSES/) | 樹中使用的各授權 SPDX 文本 |
| [docs/](docs/) | 三語文件 |

## 參與貢獻

歡迎提交 PR。**每個 PR 都必須附上跑分與最佳化前後的對比資料**，否則不會被合併。詳見 [CONTRIBUTING.zh-TW.md](CONTRIBUTING.zh-TW.md)。

## 致謝

本專案建立在這些社群專案之上（依字母排序）：[UniXNU](https://github.com/UniXNU)（開機、DarwinBoot、驅動框架）、[Snapintosh](https://github.com/Snapintosh)（X2 Elite、SnapI2CHID）、[macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM)（k27 核心與 KC 工具鏈）、[xnulinux](https://github.com/AFK-surf/xnulinux)、[lenzhang/UniXNU-xiaomipad8pro](https://github.com/lenzhang/UniXNU-xiaomipad8pro)、[yzddmr6](https://github.com/yzddmr6)、[CyberK1911](https://github.com/CyberK1911)、[mccding](https://github.com/mccding)、[Mesa](https://gitlab.freedesktop.org/mesa/mesa)，以及 Apple 開源的 [XNU](https://github.com/apple-oss-distributions/xnu)。完整清單見 [tools/fetch-refs.sh](tools/fetch-refs.sh)。

## 授權

本專案原創程式碼以 [MIT 授權](LICENSE) 釋出，第三方程式碼說明見 [NOTICE](NOTICE)。各原始檔以檔頭標註的授權為準。改寫自第三方的程式碼保留原作者版權聲明（MIT / BSD / APSL）。GPL 元件（如 Ath12k Wi-Fi）以獨立元件建置，維持原授權。本儲存庫不含任何 Apple、高通或聯想的二進位檔案。
