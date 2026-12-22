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
| 內建 OLED 2944×1840 | ✅ | 60 / 90 Hz，9 段 HiDPI，原彩顯示，自動亮度 HID；26C62 上 SNS/ALS 串流需先完成 #31 + ALS 探針測試才啟用（見下方說明） |
| NVMe SSD / APFS | ✅ | 從內建 SSD 開機，APFS 讀寫，附 LBA 寫入保護白名單 |
| 鍵盤 / 觸控板 / 觸控螢幕 | ✅ | 原生多指手勢，觸控螢幕綁定內建顯示器 |
| USB（xHCI） | ✅ | USB 2/3 周邊 |
| Wi-Fi（WCN7850） | ✅ | WPA2 / WPA3，選單列選擇網路，開機自動連線 |
| 藍牙 | 🟡 | 經典耳機/滑鼠已驗證；BLE VSC 0xFCE9 701 修正已納入 26C62 候選建置，待真機驗證（#40） |
| AirDrop | 🟡 | 參考建置可用；26C62 使用者實測失敗（AWDL/BLE，#33/#40），修正已暫存待真機驗證 |
| 揚聲器 / 麥克風 | ✅ | 四揚聲器外放，內建麥克風錄音 |
| 電池 | 🟡 | 電量、循環、健康度、最大容量與 PowerLog 紀錄正常；2026-12-21 部署的新 KC 包含帶符號電流/EMA 回退；新 KC 拔電平均 −3.07 A、剩餘時間 137–195 分鐘有效，充電 +1.81…+2.00 A（+16.74 W）、容量與充滿時間上升，低電量 CPU/GPU 上限已驗證；滿電 `TimeRemaining=0`/`FullyCharged=Yes`（遠端 #43 仍開放） |
| OV02C10 前置相機 | 🟡 | 選配驅動程式和 CMIO 延伸功能；`X1E Camera.app` 直連錄影與隱私開關已驗證。`X1E Camera` 延伸功能已是 `[activated enabled]`；`X1E FaceTime HD Camera` 已列舉，CMIO 抓幀與 Photo Booth 預覽乾淨；騰訊會議可選用並顯示該相機，但預覽出現不規則白色區塊渲染缺陷（未解決，不宣稱修復） |
| YogaStatus 選單列（選用） | ✅ | 從 OPP `userland/menubar` 移植的 profile 驅動 `YogaStatus.app`（BSD-2-Clause-Patent）：顯示 CPU 三叢集、記憶體、網路、電池、GPU 頻率/溫度、90 Hz 重新整理率與亮度；省略無硬體 boot-switch/旋轉控制；實機快照已驗證，登入項目已暫存 |
| [Hexagon NPU](docs/zh-TW/npu.md) | 🔧 | 原況文字 K1B `630 ms`、Super Resolution 整圖卸載快 `2.4x`、Face Tracking VTCM 分塊 `21.6 ms`，開啟 `NM_V2_NPU_OFFLOAD=1` 時 Geekbench 7 Metal 達 **22,418** |
| 4K 影片硬體加速 | 🟡 | 硬體 H.264/HEVC 編碼與一般解碼工作階段可用；4K HEVC 半虛擬化解碼仍失敗（`decOpen failed`，#41）；`x1e-vtpv-dec-disabled` 軟體回退開關切換已實測，不宣稱硬體 4K HEVC 已修復 |
| 外接顯示器（USB-C DP） | 🟡 | CYS 2560×1600@144 三埠已實測；通用 EDID 模式（SAC DM72u 3840×2160）、外接 head 幾何/取幀、寬高比適配退回與游標映射已納入已部署 26C62 KC；SAC DM72u 4K 鏡像畫面、`X1EExternalFetch=Yes`/外接 flips 增長/fallback 0、雙獨立螢幕擴展、鏡像↔擴展切換、點擊測試與熱插拔恢復均已實機驗證（遠端 #36/#39 仍開放） |
| 一線通觸控顯示器 | ✅ | 一條 USB-C 線同時傳輸畫面、觸控與 USB，觸控綁定外接螢幕，最多 10 指（實測 CYS 2560×1600 觸控螢幕） |
| Thunderbolt / USB4 通道 | 🔧 | 實驗性獨立建置（尚未合入日用 KC）：三埠 Host Router 冷啟動與系統資訊列舉、CL0 穩定建鏈、與 MacBook Pro 雙向 XDomain 發現及 ThunderboltIP 網路橋接 `en5`（雙向 `ping` 0% 遺失，Yoga→Mac **3.189 Gbps**）；RX 4096 B TSO 分片、x2 20G、PCIe/USB3/DP 通道與熱插拔開發中 |
| 睡眠與喚醒 | ⏳ | 待驗證 |
| iPhone 鏡像輸出 / 並行 / 接力 | ⏳ | 待驗證 |

✅ 已在實機驗證 · 🟡 有條件驗證或修正已暫存待真機驗證 · 🔧 除錯中 · ⏳ 待驗證。目前只在 Yoga Slim 7x（83ED，32 GB）上驗證過，其他驍龍 X 機型尚未確認相容。

**26C62 實測說明（2026-12-21）：** 乾淨整合分支通過 31 項 host tests 並建置出整合 26C62 KC/ADT。**新 KC/ADT 與 CMIO 維護 TOML 已於 2026-12-21 UTC 經使用者核准的 Ubuntu Live 會話部署並啟動**（全量 ESP 備份、讀回雜湊、`BootOrder`/`BootNext` 未改、3 次正常重開機）。低電量模式 CPU/GPU 上限、AC 滿電電池欄位與新 KC 配對的 NativeMetal bundle `0a65110c…`（`gl_mipmap_test`，舊備份 `c4b488cb…`）已直接驗證，Photos `CAMetalLayer setPixelFormat` 已修（使用者確認相片正常）；Weather 15:51 的 `CAMetalLayer setPixelFormat` 崩潰已由 bundle `1f1e5289…` 的 Weather XR 策略修復（程序/視窗存活，畫面待目視確認）。#41 4K HEVC 解碼仍為 `decOk=0` / VT-DS `-12903`；#31/#32/#33 上游修正後仍有 ALS `ambient_light:0`、早期時鐘 Dec 2、AWDL/IPv4 殘餘；#42 離線修正已測但 live Preboot 未改；CMIO 延伸功能已安裝為 `[activated waiting for user]`（待使用者點擊）；PR #29 睡眠維持停用（`x1e_sleep_enable=0`）；USB4 維持 opt-in/僅 26C60。SAC DM72u 4K 外接、拔電/充電、CMIO 啟用及其它實體驗證仍為 **PENDING_USER**；證據位於 `local-recovery/26c62/next-goal/` 與 [install.md](docs/zh-TW/install.md#9-免重裝更新與版本升級)。

**晚間實機驗證更新（2026-12-21 UTC，同一已部署 KC/TOML）：** SAC DM72u 4K 鏡像畫面正常；外接 head 報告 `X1EExternalFetch=Yes`、flips/swaps 單調增長（6117→31435）、fallback 0/skips 0、cursor 561→26246，10–15 分鐘 WindowServer 游標/type-11 錯誤為 0。Quartz 擴展模式得到兩個獨立顯示器（DM72u 3840×2160@60 + Color LCD 2944×1840@90）；兩輪鏡像↔擴展切換與雙螢幕點擊測試通過（`ALL_DISPLAYS_CLICKED windows=2 distinct=2`），恢復鏡像並完成熱插拔恢復。電池放電平均 −3072 mA（raw 容量 −62 mAh、剩餘 137–195 分鐘）；充電平均 +1910 mA（+16.739 W、容量 8252→8264、充滿時間 18→19 分鐘）；擴充基座+充電下低電量上限（`2515200 kHz`/`gpuMaxOpp=2`）再次驗證並恢復。CMIO 延伸功能經維護啟動 `lp-sip0=2051` + 系統設定開關變為 `[activated enabled]`，預設 `2050` 重開機保持；`X1E FaceTime HD Camera` 已列舉，TCC 授權後的 CMIO 應用抓到乾淨 1920×1080 幀（`phase7c-cmio-gui.png`），Photo Booth 預覽乾淨。騰訊會議 3.50.0 在 TCC 允許後可選用並顯示相機，但預覽閃爍不規則白色區塊（`phase7c-tencent-stripes-screenshot.png`）——僅騰訊渲染/GPU 路徑出現，**未修復**。新 KC+bundle 的 `gl_mipmap_test` 返回 `GL_MIPMAP_OK`；ALS/FastRPC 仍 `ambient_light:0`/`reports=0`/缺 `oemconfig.so`；#41 仍 `dec=4 decOk=0`；Photos（13，`CAMetalLayer setPixelFormat`）、Weather（7，VFX/Swift）與 cryptexd（33，live Preboot 未改）仍未解決。仍延後：3 次正常關機/`shutdown_stall`、AirPods/AirDrop/AWDL/IPv4 實機、live Preboot 修復（需單獨核准）、USB/dock 除顯示熱插拔、遠端 GitHub 更新。證據：`local-recovery/26c62/next-goal/phase7c-physical-results.md`。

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
| [docs/](docs/) | 三語文件 |

## 參與貢獻

歡迎提交 PR。**每個 PR 都必須附上跑分與最佳化前後的對比資料**，否則不會被合併。詳見 [CONTRIBUTING.zh-TW.md](CONTRIBUTING.zh-TW.md)。

## 致謝

本專案建立在這些社群專案之上（依字母排序）：[UniXNU](https://github.com/UniXNU)（開機、DarwinBoot、驅動框架）、[Snapintosh](https://github.com/Snapintosh)（X2 Elite、SnapI2CHID）、[macOS-DroidVM](https://github.com/Droid-VM/macOS-DroidVM)（k27 核心與 KC 工具鏈）、[xnulinux](https://github.com/AFK-surf/xnulinux)、[lenzhang/UniXNU-xiaomipad8pro](https://github.com/lenzhang/UniXNU-xiaomipad8pro)、[yzddmr6](https://github.com/yzddmr6)、[CyberK1911](https://github.com/CyberK1911)、[mccding](https://github.com/mccding)、[Mesa](https://gitlab.freedesktop.org/mesa/mesa)，以及 Apple 開源的 [XNU](https://github.com/apple-oss-distributions/xnu)。完整清單見 [tools/fetch-refs.sh](tools/fetch-refs.sh)。

## 授權

本專案原創程式碼以 [MIT 授權](LICENSE) 釋出，第三方程式碼說明見 [NOTICE](NOTICE)。各原始檔以檔頭標註的授權為準。改寫自第三方的程式碼保留原作者版權聲明（MIT / BSD / APSL）。GPL 元件（如 Ath12k Wi-Fi）以獨立元件建置，維持原授權。本儲存庫不含任何 Apple、高通或聯想的二進位檔案。
