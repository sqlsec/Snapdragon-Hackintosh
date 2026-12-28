# Deep Sleep (X1E-78-100 / Yoga Slim 7x)

[简体中文](../zh-CN/sleep.md) · [繁體中文](../zh-TW/sleep.md) · **English**

This document describes the native deep sleep architecture, default settings, hardware safety boundaries, and raw `mWh` hardware measurements on Lenovo Yoga Slim 7x Gen 9 (Qualcomm `X1E-78-100` / Hamoa) running macOS 27.3 (Build `26C60`).

> **Updated 2026-12-28 (26C62).** The 26C62 profile now uses this sleep stack (Phase A `x1e-sleep=1`). Energy rows below were measured on earlier 26C60 builds unless noted; the 2026-12-28 external-display sleep run uses 26C62.

## Architecture Overview

1. **Full Driver Power-Tree & Peripheral Power-Down**:
   - **Display & Samsung 3K OLED Cold Power-Off**: Halts DPU `INTF_5` scanout, sets `DISPCC MDSS_GDSC HW_CTRL` + gates `MDP/AHB CBCR`, transitions eDP to DPCD D3, and follows Samsung `ATNA45DC02-0` Note 3 power-off sequencing (deassert PMC8380 `EL_ON3`, wait 25 ms before stopping scanout, and wait 160 ms from `EL_ON3=0` before cutting `TLMM GPIO 70 / VREG_EDP_3P3`). On wake, runs `SW_MAINLINK_RESET` + Link Retrain, restores `DPCD 0x0300..0x030B` / `0x0720` and brightness, and pulses **`MMSS_DP_SDP_CFG3 (0x0AEA064C) UPDATE_SDP (1 -> 0)`** to re-transmit the VSC SDP for instant panel bring-up.
   - **GPU / VPU / Audio / Bluetooth / Wi-Fi / Storage / USB**: GPU (GMU Slumber + RSCC `PDC_SLEEP` vote drop + `GPU_CC CX_GDSC HW_CTRL` + clock gating), VPU33 (full sleep power-down), Audio (drops all 13 PRM votes + 3 WSA LDOs), Bluetooth (gates SE6-exclusive clock without touching the shared QUP1 bus), Wi-Fi (AWDL quiesce + WMI WoW + MHI M3 without asserting `PERST#`), NVMe (Flush + PS3/PS4 + ASPM L1), USB (halts 3 xHCI threads + DWC3 gate), I2C-HID, and ALS all hook cleanly into `IOPower`.
   - **ADSP & EC Coordination**: ADSP Power-Limits Modern Standby GLINK channel (pushes `adsp_isl` residency to `~96.7%` and cuts ADSP wake rate to `~10 Hz`), ADSP SMP2P `sleepstate` bit 12 notification, AOSS QMP `load_state off -> on` alignment, and Lenovo Yoga EC Modern Standby handshake.
2. **Board-Level Power Gating**: Tiered GCC 18-GDSC collapse/restore (`X1EBoardPower.h`) and spec-ordered PCIe ASPM L1/L1SS entry/exit.
3. **Native Zero-Trampoline Power-Down (`pd_mode=4`)**: All 11 secondary cores power off via native XNU `processor_sleep -> PSCI_CPU_OFF`. In the single-core IRQ-masked window, the boot core arms Lid PDC pin 138 (`INTID 756`) and a 30 s always-on QTMR watchdog slice (`0x17801000`, `INTID 38`), parks EL1 timers far ahead (`timer_park=2`: `CNTV_CTL=0` + `CNTP=far|3`), programs APPS RSC DRV2 (`0x17520000`) `SLEEP TCS 3..4` / `WAKE TCS 5..6` (default `rpmh_mask=0x546`: `BCM + DDR_ZERO + MM_BCM + CORE_ARC + MXC_ARC`), and enters native zero-trampoline `PSCI_CPU_SUSPEND (0x4200c354)` (live-switchable back to `PSCI_SYSTEM_SUSPEND 0xC400000E`) for full APSS cluster hardware power-down.
4. **Cross-Sleep 19.2 MHz -> 24 MHz Clock Compensation**: `x1e_cntvct_delta_to_ns()` converts raw `CNTVCT` ticks overflow-free into the 24 MHz XNU timebase, eliminating the 20% offline wake-clock skew.
5. **Raw `mWh` Battery Telemetry**: `X1EBattery.h` exports raw ADSP `mWh` energy (`debug.x1e_batt_raw`, `71,440 mWh` design/full scale), replacing earlier 12-minute `mAh` short-window estimates that suffered from fuel-gauge quantization drift.

### External-display sleep guard, GWDT and GPU idle reclaim (2026-12-27/28)

- **External-display sleep guard (XNU patch 0047).** While `X1EExternalDisplay` reports an online DP/HDMI display, XNU skips native `PSCI_CPU_SUSPEND` and RPMh DDR/MMNoC/ARC vote withdrawal; the board skips GDSC/DISPCC power-down and the GPU skips idle sweep, slumber and clock gating. `x1e-dp0d` treats `EBUSY` during the wake escort as borrowed ownership. `machdep.x1e_sleep` reports `ext=`, `rpmh_skip=` and `wdt=` counters.
- **GWDT ownership fix.** The GCC watchdog uses control `0x1C840000` and refresh `0x1C850000`, saves/restores WCS/WOR, scales WOR from `CNTFRQ`, and keeps an escort thread pinging for 180 s after wake.
- **GPU imported-BO idle unpin.** Imported BOs are unpinned after fence completion and idle imports are swept after 2000 ms (`x1e-gpu-idle-unpin-ms=0` disables). Counters: `X1EGpuIdleUnpins`, `X1EGpuIdleUnpinMiB`, `X1EGpuSlumberEntries`. All sweep/slumber/clock-gating paths are suppressed while a system sleep is active.
- **Measured external-display sleep (2026-12-28, 26C62).** 6 h 08 m Idle Sleep with a 4K60 external display online, keyboard wake, no reboot; `machdep.x1e_sleep` captured `ext/rpmh_skip/wdt`. The `debug.x1e_sleep_max=30` timer auto-wake test did not wake at 30 s and showed two boottime changes without a panic; do not use it for acceptance.

## Measured Results (Raw `mWh` Energy Scale)

> **History note.** The clamshell energy rows below are from earlier 26C60 evaluation builds; the external-display sleep guard results above were measured on the 26C62 baseline.


> Machine: Lenovo Yoga Slim 7x Gen 9 (`X1E-78-100`, 32 GB RAM, Samsung 3K OLED `ATNA45DC02-0`, macOS 27.3 `26C60`, BIOS `Flip to Boot = Disabled`). All figures are computed from raw `mWh` deltas over `>= 30 min` unplugged clamshell runs.

| Stage | Measured Clamshell Power (Battery) | APSS Power-Down Ratio | Notes |
| :--- | ---: | ---: | :--- |
| Initial S2Idle baseline (measured) | `10 – 13 W` | `0%` | Warm chassis; sporadic Wi-Fi `-108` hang on wake |
| Driver power tree + Retention (measured) | `7.57 W` | `0%` | 5.57 h stable without hangs |
| `pd_mode=4` + `rpmh_mask=0x42` (R0 baseline, 4 h battery re-check) | `~3.93 W` | `>99%` | Re-measured on raw `mWh` scale (supersedes early 12 min `mAh` estimate) |
| R1 + R2 peripheral vote drops (VPU / Audio / BT / GPU RSCC / ADSP PLD, 52 min battery) | Gross `3.47 W` / Pure `~3.59–3.66 W` | `99.6%` | `3,280 mWh` net drain; `adsp_isl ~96.6%` (`~10 Hz` wakes) |
| Stock Ubuntu 6.17 `deep` reference (measured) | `~3.05 W` | `apss` increments | `aosd/cxsd/ddr` also stay 0 |
| **This PR (R3.4 OLED cold power-off + `rpmh_mask=0x146`, 8h24m overnight battery)** | **Gross `1.28 W` / Pure `~1.25 W`** | **`99.48%`** | `60,750 -> 49,960 mWh` (`10,790 mWh` / 15% net drain); 1,003 consecutive 30 s slices, 0 reboots, 0 spurious wakes, 0 errors, `adsp_isl 96.69%`, instant lid-open display; ~**56 hours** estimated standby from full `71.44 Wh` |
| **This PR (R4.1 full default stack, 68m20s battery run)** | **Gross `1.36 W` / Pure `~1.28–1.32 W`** | **`99.05%`** | `66,130 -> 64,580 mWh` (`1,550 mWh` / 3% net drain); `rpmh_mask=0x546 + gpu_rscc=2 + dispcc=2 + timer_park=2 + psci_ss3=1`, 136 consecutive slices, 0 reboots, 0 errors, `adsp_isl 96.68%`, `120 ms` lid-open display |

> **Scope note on `CXSD / AOSD / DDR LPM`**: All R4.0/R4.1 additions (`rpmh_mask=0x546` adding `mxc.lvl`, `gpu_rscc_sleep=2`, `dispcc_sleep_mode=2`, `timer_park=2`, `psci_ss3=1`) are verified both individually and together across a 68-minute (136-slice) unplugged clamshell run. Under the current Gunyah EL2 -> macOS EL1 architecture (matching stock Ubuntu 6.17), AOP `cxsd/aosd/ddr` counters remain `0` because `MDSS_GDSC` retains DPU 9.2 register context alongside PCIe/EL1 barriers, making `~1.25–1.30 W` the hardware floor for this architecture; dropping further requires bypassing Gunyah to EL2 and cold-rebuilding the DPU, which is outside this PR's stability boundary.

> **Current boot-args budget (2026-12-28).** `config/unixnu.toml` currently tops out at `1013/1023 B`; a deployed TOML can differ (the live baseline uses `1019/1023 B`). Check any edited TOML with `python3 tools/check-bootargs-len.py`.

## Defaults, Boot Arguments & Rollback

> `config/unixnu.toml` boot-args are close to UniXNU's `1023-byte` limit (current template max `1013/1023 B`), so all verified sleep optimizations default to **enabled in code** without consuming extra boot-arg bytes.

* **Enable**: Keep `x1e-sleep=1 x1e-gpu-slumber=1` on the chosen `unixnu.toml` entry to activate the full stack out of the box:
  * Kernel defaults: `pd_mode=4`, `rpmh_mask=0x546`, `pdc_mode=3`, `timer_park=2`, `psci_ss3=1`, `cpuidle=1`.
  * Driver defaults: `edp_pwr_sleep=1` (`flags=0x1F`), `edp_d3_mode=2`, `dpu_sleep_mode=1`, `dispcc_sleep_mode=2`, `board_gdsc_mode=3`, `gpu_rscc_sleep=2`, `vpu_sleep_mode=1`, `audio_sleep_mode=2`, `bt_sleep_mode=2`, `adsp_pwr_lmts=1`, `adsp_smp2p_sleep=1`, `ec_sleep_mode=1`, `aoss_cxsd_only=0`.
* **Live hot rollback (no reboot, no `sudo`)**:
  ```bash
  sysctl -w debug.x1e_sleep_rpmh_mask=0
  sysctl -w debug.x1e_sleep_pd_mode=0
  sysctl -w debug.x1e_edp_pwr_sleep=0
  sysctl -w debug.x1e_dispcc_sleep_mode=0
  sysctl -w debug.x1e_gpu_rscc_sleep=0
  ```
* **Boot-arg emergency rollback**: Add `x1e-sleep-pd=0 x1e-sleep-rpmh-mask=0 x1e-sleep-pdc=0 x1e-edp-pwr-sleep=0` (or `x1e-sleep=0`). Per-feature boot-arg overrides are also supported: `x1e-sleep-psci-ss3=0`, `x1e-sleep-timer-park=1`, `x1e-dispcc-sleep-mode=0`, `x1e-gpu-rscc-sleep=0`, `x1e-adsp-smp2p-sleep=0`.

## Verification and telemetry

```bash
pmset -g log | grep -E 'Sleep|Wake'
sysctl machdep.x1e_sleep
sysctl debug.x1e_sleep_enable debug.x1e_sleep_max
ioreg -l -w 0 | grep -E 'X1EGpuIdleUnpins|X1EGpuIdleUnpinMiB|X1EGpuSlumberEntries'
```

Expect `ext=1` and rising `rpmh_skip` while an external display is online, `wdt=` counters from the GWDT escort, and the GPU idle counters increasing under normal compositing. To disable only the idle BO sweep for diagnostics, add `x1e-gpu-idle-unpin-ms=0` to a separate boot entry.

## Hardware Safety Red Lines (Do Not Enable)

* **Forbidden RPMh mask bits**: Never enable `0x10 (mmcx.lvl)` (powers down DPU, causing permanent black screen until reboot), `0x80 (xo.lvl)`, or `0x800 (lnoc.lvl / xo2.lvl)` (both trigger an immediate hard reboot back to Ubuntu; `0x800` is blocked by the `0x7FF` sysctl/boot-arg ceiling).
* **Peripheral & firmware constraints**: Never gate the shared QUP1 bus clock during Bluetooth sleep (breaks the I2C9 touchscreen and causes SError); never assert `PERST#` during Wi-Fi sleep; keep BIOS `Flip to Boot = Disabled`.
