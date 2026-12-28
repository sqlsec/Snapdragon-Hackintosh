# 運作原理

[简体中文](../zh-CN/architecture.md) · **繁體中文** · [English](../en/architecture.md)

## 開機鏈

```
按下電源
  └─ 原廠 Insyde UEFI（Gunyah 虛擬機監視器位於 EL2）
       └─ UniXNU.efi           開機選單，讀取 EFI/UniXNU/unixnu.toml
            └─ DarwinBoot.efi  相當於 iBoot：載入 KC、ADT、信任快取與韌體 addon，ExitBootServices
                 └─ XNU（EL1） xnu-12377 + patches/xnu-x1e，三叢集 SMP（預設 12 核；可選 10 核 X1P-64-100 設定）
                      └─ 原生 kext + macOS 27.2 / 27.3 內建 kext → launchd → WindowServer → 桌面
```

- **不取代 Gunyah**：XNU 與 Windows、Linux 一樣執行在 EL1。看門狗、DSP 啟動與部分 SMMU 由 Gunyah 或 TrustZone 處理，驅動程式透過 SCM / PAS 呼叫使用這些服務。
- **DarwinBoot 記憶體視窗**（[問題 #4](https://github.com/sqlsec/Snapdragon-Hackintosh/issues/4)）：ADT 要求 8 GiB。連續可用區至少有 8.5 GiB 時，優先在高位址依核心偏移對齊，頂端保留 256 MiB 給 DXE。配置失敗便回到原低位址。0035 僅接管視窗下方的合格頁面。83ED 32 GB 歷史實測接管 5,701,120 頁，拒絕 0 頁，`hw.memsize_usable` 為 31,941,722,112 位元組。
- **ADT**：由 `tools/stage1-kernel/build_x1e_adt.py` 產生，包含 CPU 拓撲、GIC、PSCI、機型身分（Mac17,11），以及從 `config/machine.env` 讀取的序號與卷宗 UUID。預設 `--soc x1e80100-83ed` 為 12 核 / 32 GiB；`--soc x1p-64-100-16g` 為 10 核 4+3+3 / 16 GiB 的選配配置。CPU 調頻的利用率分叢集取樣與 `x1e-memlat` 的 SCMI 遮罩在執行時透過 `ml_get_cpu_number()` 探測拓撲，失敗時回到 12 核預設。
- 預設 `legacy` 使用 27.2（26B123）vma2 驅動程式搭配 27.3 系統碟。實驗設定 `26C62` 使用同版 27.3 驅動程式，`26C62-control` 用 27.2 驅動程式作對照。

## 核心修補（`patches/xnu-x1e/`）

基線是 macOS-DroidVM 的 k27 樹（xnu-12377，提交 `2681bf7`），依 `series` 順序套用修補。主要內容：

| 範圍 | 修補 |
| --- | --- |
| CPU 啟動與 SMP | 0001（16 CPU、Aff2 三叢集）、0008、0031（快取幾何）、0032（SSBS） |
| 主控台與診斷 | 0003、0004、0011–0014、0018、0019（NVMe 日誌環） |
| 記憶體 | 0005、0027（16K 使用者 VA 對齊）、0035（DRAM 外區域、48 位元分頁表） |
| macOS 27 相容 | 0015、0016、0017、0022、0030、0036、0039、0040 (ANE)、0041 (26C60/26C62)、0042 (VOLFS)、0043 (no-assert)、0044 (mockfs=24) |
| 電源 | 0002、0020（重設追蹤）、0028、0029（開機卡住看門狗）、0038（S2Idle） |
| 效能 | 0024（UI 關鍵執行緒群組）、0025（熱路徑快取與 idle）、0033、0037 |

## 原生驅動程式（`tools/stage1-kc/`）

全部採淨室撰寫：Linux、Windows 驅動程式與 ACPI 表只作為規格參考，不複製程式碼。

| 目錄 | 驅動程式 | 功能 |
| --- | --- | --- |
| `native-nvme/` | X1ENVMeBlock | NVMe 區塊裝置、GPT 寫入白名單、核心日誌環、APFS 線上擴充 |
| `native-display/` | X1EGopDisplay | DPU 掃描輸出、90 Hz、HiDPI、PCC 色彩、10 bit、背光、環境光、電池、CPU 調頻、記憶體調頻、Type-C DP |
| `native-gpu/` | X1EAdreno* | Adreno X1-85：GMU、CP 環、分頁表、搶占、DCVS、slumber、UBWC 掃描輸出 |
| `native-input/` | X1EI2CHID | GENI I²C + HID：鍵盤、精確式觸控板、Goodix 觸控螢幕（基於 Snapintosh SnapI2CHID，MIT） |
| `native-usb/` | X1EUsbXhci | DWC3 xHCI |
| `native-wifi/` | X1EWifi | WCN7850 Wi-Fi（獨立建置的 GPL Ath12k 元件）、Apple80211 介面、AWDL（AirDrop） |
| `native-bt/` | X1EBluetooth | GENI UART + QCA 藍牙、`/dev/cu.BLTH`、H4 |
| `native-audio/` | X1EAudio | ADSP AudioReach、SoundWire，以及配套的 CoreAudio HAL 外掛 |
| `native-video/` | X1EVpu33 | Iris VPU 3.3 硬體編解碼 + VideoToolbox 常駐程式 |
| `native-camera/` | X1ECamera | OV02C10 / CAMSS → `tools/stage5-camera/` (ISP, CMIO) |
| `native-cdsp/` | X1ECdspNpu | Hexagon v73 / FastRPC → `tools/cdsp-npu/` (HMX, `x1e-npud`, `x1e-aned`) |
| `native-aes/` | X1ESoftwareAES、X1EEAN | AES 與平台替身 |
| `native-usb4/` | X1EUsb4 | 三埠 USB4 主機路由器、外接 NVMe 的 PCIe 通道、XDomain 探索、ThunderboltIP 網路橋接與系統資訊面板 |

GPU 使用者空間是 Metal 外掛 `NativeAdrenoMetalV2.bundle`，基於 UniXNU/NativeMetal（MIT）與 Mesa 編譯器，修補見 `tools/stage4-native-metal/`（選用的 `X1E_PHOTOS_XR=1` 照片 / Color LCD XR 相容模組見 `tools/stage4-native-metal/photos/`）。WindowServer 的 Apple 私用兩平面 YCbCr/P010 IOSurface 格式由固定版本的 `nm_ycbcr_2p_metallib.h` GPU pass 轉換為 RGB（位於 `tools/stage4-native-metal/ycbcr/`，移植自 deanu/NativeMetal-A830；來源倉庫無 LICENSE 檔案，標頭檔本身無 SPDX 標記），因此在宣告 Apple1–Apple3 GPU family 後，動態航拍桌布仍保持正確顏色。系統 `RenderBox` 框架為 YogaStatus 與登入視窗申請的私有格式 550（`RGB10A8_2P_XR10`）仍被拒絕；Y4 實測背景模糊、圓角與透明度無可辨可見差異，因此不新增 `RGBA16Float` 替代。

### USB4、ThunderboltIP 與 DisplayPort 共用連接埠

**驅動設計**　USB4 預設關閉（`X1E_USB4=0`）。Type-C 控制器分別回報各埠協商出的模式。`X1EUsb4` 只接管正在使用 USB4 的連接埠，並儲存 PHY 與側帶接腳設定。換接 DP Alt Mode 螢幕時，驅動程式關閉 USB4、還原設定並釋放連接埠。關閉 PHY 前先保持 MISC 重設訊號，使控制器能再次啟動。

- **外接螢幕**　`X1ETypecDp.h` 讀取螢幕 EDID，在連線頻寬範圍內選擇時序，逐段訓練 DisplayPort 連線。左下埠用過螢幕後，如果首次 USB4 Gen3 協商停在 `CLd`，驅動程式會確認連接埠閒置、線材和時脈有效，再重設一次 PS8830 訊號重定時器。左上和右側沿用一般協商流程。
- **儲存**　對實測的 ASM246x 外接盒，`X1EUsb4UsbHold` 在 Type-C 協商期間暫時占用 USB 儲存介面。USB4 驅動程式列舉下游路由器，建立 PCIe 通道，透過 `X1EUsb4NvmeBlock` 註冊外接 SSD。若斷線觸發 Wi-Fi 韌體復原，獨立的 Wi-Fi 元件會保護 DMA 配置中繼資料，並延後 AWDL 操作。
- **網路**　XDomain 探索對端及其網路服務。ThunderboltIP 協商端對端流量控制，傳送分段的預設有效負載為 2032 位元組。

**實測範圍**　Yoga Slim 7x 可以在不同連接埠同時使用直連 BOE 螢幕和 USB4 外接盒。USB4 顯示通道、USB3 通道、USB3 與雙通道 DP 共用的擴充底座、DSC 壓縮均尚未支援。3840×2400 120 Hz 走 HBR3 四通道，不壓縮，每通道 6 位元色彩。[安裝](install.md#usb4) · [實測](benchmarks.md#dec23)

專案更新使用確定性 tar 映像 + JSON 清單，宿主 CLI `tools/x1e-update.py` 只對已掛載目標樹規劃/套用，逐檔驗證 SHA-256，保留備份並支援 `.x1e-prev` 還原，同時拒絕 Data 前綴。System/Preboot 跨版本僅支援離線根目錄（Tart VM 或磁碟映像）並做更新前後 Data 指紋比對；macOS 的 `msdos` 寫入 ESP 可能失敗，應從 Ubuntu Live 執行。trust-cache 模組由掃描產生並在部署前驗證；Preboot 的 `com.apple.security.cryptexd` 狀態目錄可離線檢查/修復（#42）。

## 26C62 狀態快照（2026-12-21）

- 乾淨整合分支通過 31 項 host tests；整合 26C62 KC `1955b26e…`/ADT `0158707a…` 與 CMIO 維護 TOML `e124835c…` **已於 2026-12-21 UTC 經一次核准 Ubuntu Live 會話部署並啟動**（全量 ESP 備份拉回/校驗、讀回雜湊、`BootOrder`/`BootNext` 未改、多次正常重開機）。仍延後：3 次正常關機、AirPods/AirDrop/AWDL/IPv4、live Preboot 修復（需單獨核准）、USB/dock 其餘實機、遠端 GitHub 更新。
- 外接 DM72u 4K 實機驗證：鏡像視覺正常、`X1EExternalFetch=Yes`、外接 flips/swaps 持續增長、外接 fallback 0；Quartz 擴展模式得到獨立 DM72u 3840×2160@60 + Color LCD 2944×1840@90，鏡像↔擴展兩輪、雙螢幕點擊測試（`ALL_DISPLAYS_CLICKED windows=2 distinct=2`）與熱插拔恢復通過。電池放電平均 −3072 mA/剩餘時間有效，充電 +1910 mA（+16.739 W）/容量與充滿時間上升，擴充基座+充電下低電量上限再次驗證；完整證據 `phase7c-physical-results.md`。
- 重建的 NativeMetal bundle（`0a65110c…`，舊備份 `c4b488cb…`）已與新 KC 配對並通過 `gl_mipmap_test`；Photos `CAMetalLayer setPixelFormat` 已修（使用者確認相片正常）；Weather 15:51 的 `CAMetalLayer setPixelFormat` 崩潰已由 bundle `1f1e5289…` 的 Weather XR 策略修復（程序/視窗存活，畫面待目視確認）。#41 4K HEVC 解碼仍為 `decOk=0` / VT-DS `-12903`；`x1e-vtpv-dec-disabled` 軟體回退開關切換已實測。
- 上游 #31–#33 修正已納入，但實機探針仍有 ALS `ambient_light:0`/`reports=0`、早期時鐘 `Dec 2`、AWDL/IPv4 殘餘；新 ADT/KC 已出現 `IORTC`/platform-name；#42 `repair-preboot` 僅在離線根目錄驗證，未寫 live Preboot；CMIO 維護啟動 `lp-sip0=2051` + 使用者系統設定開關已使延伸功能 `[activated enabled]`（預設 `2050` 重開機保持）；X1E FaceTime HD Camera 已列舉、CMIO 抓幀與 Photo Booth 乾淨，但騰訊會議預覽白塊僅出現在騰訊渲染/GPU 路徑，未解決；PR #29 睡眠維持停用（`x1e_sleep_enable=0`）；USB4 預設關閉，可選 U1 建置接受 26C60/26C62（`X1E_USB4=0`，顯式 `x1e-usb4=7`）。
- 安全邊界：ESP 部署僅於明確核准、全量備份與還原保障下執行；後續 live Preboot/韌體/BootOrder 寫入仍需明確核准；更新/信任工具已做 dry-run/SHA-256/還原測試；不宣稱 Sealed/SSV/FileVault/線上 OTA/SEP。
- 視訊狀態欄位：`debug.x1e_vpu_status` 中 `dec` 是硬體解碼影格數，`decOk` 是 VPU D0 自檢標記（不是解碼成功次數或故障判據）。
- **2026-12-21 night-goal 增量：** PR #47（CDSP 共用 MXC）與 PR #55（增量更新器由 `tools/update.py` 實作，`tools/x1e-update.py` 保留擴充工具並委派增量指令）已合入整合分支並通過 host tests；PR #47 的 KC 僅 staging，待使用者部署。CMIO 0.2 增加 BT.709 420v、24 緩衝 Metal 相容池與單調 PTS；host/實機探針通過，但已啟用的系統延伸仍為 0.1，直到使用者透過 `macos-cmio` 維護開機啟用。NativeMetal bundle `724c1f76…2790d`（XR + OPP Apple1..3 家族策略）已安裝，探針顯示 Apple1–3 為真、Apple4+/Metal3 為假、`gl_mipmap_test` OK；Photos/Weather GUI 複測仍 `PENDING_USER`。`YogaStatus.app`（`0c3b90e615`/`af4e7427ac`，已安裝二進位 `80aad1f0…486f`）由 `boards/yoga-83ed/status-profile.json5` 驅動，host 測試、實機快照與還原均已驗證；無 boot-switch/旋轉控制，不修改 Dynamic Island/圓角檔案。殘餘唯讀取證：ALS 因缺少 `/private/var/firmware/.../sensors` 目錄而阻塞（`oemconfig.so` miss、`reports=0`）；#42 live Preboot 唯讀且缺 `com.apple.security.cryptexd`（離線修復通過）；#41 仍 `dec=2 decOk=0`；`x1e_sleep_enable=0` 未改。

- **2026-12-23 YCbCr/視訊收尾結果：** 雙平面 540/543 直接讀取原圖（通道序 swizzle + `chroma_linear=1`，不做轉換複製）在 YOGA 子集探針 `58 PASS / 0 FAIL / 6 KNOWN_DIFF`（`read()` 最近鄰已知限制）通過，`photos/test.sh` 通過；WindowServer 路徑維持 PR #75（`121 PASS / 7` 個既有 505 精度差）。Y1/Y3 實測真實程序 500/505 使用為 0，只保留每程序/格式 bind 日誌（UX-37 `KNOWN-LIMIT`）。Y4 確認 550 呼叫者為系統私有框架 `RenderBox`；同版 Apple/YOGA YogaStatus 快照與實屏、使用者 YOGA YogaStatus 截圖和登入視窗照片、宿主強制拒絕 550 對照均未見背景模糊/圓角/透明度差異，因此 550 維持拒絕（UX-38 `KNOWN-LIMIT`，不新增 `RGBA16Float` 替代）。Y5 修正閒置 `dfin` 的 `FinishDelayedFrames -12903` 與 `decOk=0` 診斷誤報；4K HEVC 90 影格硬解 `err=0 drop=0`。Y6 最終 bundle `643a5b3e…` 與 daemon `5520e043…` 已安裝並通過簽名/雜湊校驗；宿主測試 40/40、`gl_mipmap_test` `GL_MIPMAP_OK`、像素回歸在 `NATIVE_METAL_SINGLE_SAMPLE=0` 下 21/21（預設單採樣存在文件記錄的 `04_msaa4_resolve` 差異）、完整 YCbCr 探針 `58 PASS / 73 FAIL / 6 KNOWN_DIFF`（失敗項為未實作 500/505、550 拒絕、既有 240/241 差異）；重開機後使用者確認動態桌布、鎖屏、登入視窗、桌布選擇器、照片、相機、Safari 影片正常，且無崩潰報告引用最終 bundle UUID；天氣已知崩潰不在本輪範圍。

## 安全設計

- 內建 NVMe 驅動程式只接受落在 `[X1E_NVME_SAFE_FIRST, X1E_NVME_SAFE_LAST]` 區間內、且位於 Apple APFS 或 iSC 分割區之內的寫入。區間外的寫入一律拒絕，找不到符合條件的分割區時整顆磁碟維持唯讀。
- 實驗開機只用 `BootNext`，原有的 BootOrder 與備援開機項目維持不變。
- 每台機器的身分資訊由 `tools/gen-identity.py` 隨機產生，儲存庫中不保存任何真實序號。
