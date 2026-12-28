#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Read-only battery/power diagnostic for YOGA 83ED macOS (#43 / YGAP-05).
# Collects AC/battery state, signed current/time, low-power caps, TSENS cap,
# airportd/AWDL CPU and optional time-series samples. Never writes NVRAM,
# ESP, boot settings or power preferences.
#
# Measurement protocol:
#   1. AC charging: ./battery-power-diag.sh --out ac-charging.txt
#      Expect Amperage > 0 while charging, TimeRemaining/AvgTimeToFull not
#      stuck at 65535 unless genuinely full (full AC uses 0).
#   2. Unplug the charger and let it settle 10 s, then:
#      ./battery-power-diag.sh --samples 12 --interval 5 --out battery-60s.txt
#      Expect negative Amperage (or battery state discharging with |mA| > 0),
#      raw capacity falling, TimeRemaining/AvgTimeToEmpty valid minutes.
#   3. Compare external display connected vs disconnected on battery using
#      steps 2; note the display topology from `system_profiler SPDisplaysDataType`.
#   4. Compare low-power mode off/on via System Settings or `pmset -a
#      lowpowermode 1` (restore 0 afterwards); record debug.x1e_lowpower=1,
#      capped CPU/GPU OPP and unchanged debug.x1e_thermal_limit_c.
#   5. Read airportd/bluetoothd CPU and debug.x1e_wifi_awdl_stats in the same
#      snapshot to separate platform draw from AWDL/Wi-Fi CPU spin.
#   6. Keep sleep disabled (`debug.x1e_sleep_enable=0`) and restore any
#      temporary pmset value. Do not paste serials/UUIDs/IPs into reports.
set -euo pipefail

SAMPLES=0
INTERVAL=5
OUT=""

usage() {
    cat <<'EOF'
Usage: battery-power-diag.sh [--samples N] [--interval SECONDS] [--out FILE]

  --samples N        take N battery samples and print a summary (default 0: snapshot only)
  --interval S       seconds between samples (default 5)
  --out FILE         write output to FILE instead of stdout
  -h, --help         show this protocol help

Read-only on macOS: collects pmset/sysctl/ioreg/ps/top and redacts serials.
Options 1-6 in the script header describe AC, unplugged 60 s, external display,
low-power, airportd/AWDL and rollback/redaction protocol.
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --samples)
            [ $# -ge 2 ] || { echo "missing value for --samples" >&2; exit 2; }
            SAMPLES="$2"; shift 2 ;;
        --samples=*)
            SAMPLES="${1#*=}"; shift ;;
        --interval)
            [ $# -ge 2 ] || { echo "missing value for --interval" >&2; exit 2; }
            INTERVAL="$2"; shift 2 ;;
        --interval=*)
            INTERVAL="${1#*=}"; shift ;;
        --out)
            [ $# -ge 2 ] || { echo "missing value for --out" >&2; exit 2; }
            OUT="$2"; shift 2 ;;
        --out=*)
            OUT="${1#*=}"; shift ;;
        -h|--help)
            usage; exit 0 ;;
        *)
            echo "unknown option: $1" >&2; usage >&2; exit 2 ;;
    esac
done

case "$SAMPLES" in ''|*[!0-9]*) echo "--samples must be a non-negative integer" >&2; exit 2 ;; esac
case "$INTERVAL" in ''|*[!0-9]*) echo "--interval must be a non-negative integer" >&2; exit 2 ;; esac
if [ -n "$OUT" ]; then
    exec > "$OUT"
fi

redact() {
    sed -E \
        -e 's/"(Serial|SerialString|USBSerialNumber)" ?= ?"[^"]*"/"\1"="<redacted>"/g' \
        -e 's/"Serial"="[^"]*"/"Serial"="<redacted>"/g' \
        -e 's/ser=[^ ]+/ser=<redacted>/g' \
        -e 's/\b(UUID|uuid|SSID|BSSID|IPv4Address|MACAddress)=[^ ,;]+/\1=<redacted>/g'
}

batt_field() {
    local key="$1"
    ioreg -r -c AppleSmartBattery 2>/dev/null | awk -v k="\"$key\"" '
        {
            line = $0
            sub(/^[[:space:]|]+/, "", line)
            if (index(line, k " = ") == 1) {
                sub(/^.* = /, "", line)
                gsub(/^"|"$/, "", line)
                print line
                exit
            }
        }'
}

pmset_lowpower() {
    pmset -g 2>/dev/null | awk '/lowpowermode/ { print $2; exit }' || true
}

sysctl_value() {
    sysctl -n "$1" 2>/dev/null || true
}

emit_snapshot() {
    local label="${1:-snapshot}"
    echo "=== $label $(date -u +%Y-%m-%dT%H:%M:%SZ) ==="
    uname -srm
    sw_vers 2>/dev/null || true
    echo "--- pmset ---"
    pmset -g 2>/dev/null | grep -E 'lowpowermode|powermode' || true
    pmset -g batt 2>/dev/null || true
    echo "--- sysctl ---"
    for key in \
        debug.x1e_lowpower debug.x1e_sleep_enable debug.x1e_cpufreq_clusters \
        debug.x1e_thermal_limit_c debug.x1e_batt debug.x1e_batt_limit \
        debug.x1e_batt_pack debug.x1e_wifi_awdl_stats debug.x1e_vpu_status; do
        sysctl "$key" 2>/dev/null || true
    done
    echo "--- AppleSmartBattery ---"
    ioreg -r -c AppleSmartBattery 2>/dev/null | grep -E \
        '^[[:space:]]*\|[[:space:]]*"(TimeRemaining|ExternalConnected|IsCharging|BatteryInstalled|FullyCharged|CurrentCapacity|MaxCapacity|AppleRawCurrentCapacity|AppleRawMaxCapacity|Voltage|Amperage|InstantAmperage|AvgTimeToEmpty|AvgTimeToFull|CycleCount|Condition|Temperature)" = ' \
        | redact || true
    echo "--- X1EBattery ---"
    ioreg -r -c IOMobileFramebufferLegacy -l 2>/dev/null \
        | grep -E '"X1EBattery" = ' | head -1 | redact || true
    echo "--- power/wifi processes ---"
    ps -Ao pid,pcpu,comm 2>/dev/null \
        | awk 'NR==1 || $3 ~ /(^|\/)(airportd|bluetoothd|sharingd|networkserviceproxy)$/' || true
    echo "--- top summary ---"
    top -l 1 -n 0 2>/dev/null | grep -E '^(Processes|PhysMem|CPU usage|Load Avg)' || true
}

emit_snapshot "before"

if [ "$SAMPLES" -gt 0 ]; then
    echo "=== samples: $SAMPLES x ${INTERVAL}s ==="
    header="sample,epoch,external,charging,fully,currentCapacity,rawCapacity,voltage,amperage,instantAmperage,timeRemaining,avgTTE,avgTTF,lowPowerMode,lowPowerSysctl"
    echo "$header"
    tmp_csv="$(mktemp)"
    printf '%s\n' "$header" > "$tmp_csv"
    trap 'rm -f "$tmp_csv"' EXIT
    i=1
    while [ "$i" -le "$SAMPLES" ]; do
        now="$(date +%s)"
        ext="$(batt_field ExternalConnected)"
        chg="$(batt_field IsCharging)"
        fully="$(batt_field FullyCharged)"
        cur="$(batt_field CurrentCapacity)"
        raw="$(batt_field AppleRawCurrentCapacity)"
        volt="$(batt_field Voltage)"
        amp="$(batt_field Amperage)"
        iamp="$(batt_field InstantAmperage)"
        trem="$(batt_field TimeRemaining)"
        tte="$(batt_field AvgTimeToEmpty)"
        ttf="$(batt_field AvgTimeToFull)"
        lpm="$(pmset_lowpower)"
        lps="$(sysctl_value debug.x1e_lowpower)"
        row="$i,$now,${ext:-NA},${chg:-NA},${fully:-NA},${cur:-NA},${raw:-NA},${volt:-NA},${amp:-NA},${iamp:-NA},${trem:-NA},${tte:-NA},${ttf:-NA},${lpm:-NA},${lps:-NA}"
        echo "$row" | tee -a "$tmp_csv"
        if [ "$i" -lt "$SAMPLES" ] && [ "$INTERVAL" -gt 0 ]; then
            sleep "$INTERVAL"
        fi
        i=$((i + 1))
    done
    echo "=== sample summary (amperage mA, instantaneous power W) ==="
    awk -F, '
        NR == 1 { next }
        $9 ~ /^-?[0-9]+$/ && $8 ~ /^[0-9]+$/ && $8 > 0 {
            # ioreg prints AppleSmartBattery Amperage as unsigned 64-bit
            # twos-complement; convert high-bit values to negative mA.
            ma = $9 + 0
            if (ma >= 9223372036854775808.0)
                ma -= 18446744073709551616.0
            n++
            sum_ma += ma
            sum_w += (ma * $8) / 1000000.0
            if (n == 1 || ma < min_ma) min_ma = ma
            if (n == 1 || ma > max_ma) max_ma = ma
        }
        $7 ~ /^[0-9]+$/ && raw_n != 0 && raw_first_set {
            raw_last = $7
            raw_last_n = raw_n
        }
        $7 ~ /^[0-9]+$/ && !raw_first_set {
            raw_first = $7
            raw_first_set = 1
        }
        $7 ~ /^[0-9]+$/ { raw_last = $7; raw_n++ }
        END {
            if (n > 0) {
                printf "samples=%d avg_amperage_mA=%.1f min_mA=%d max_mA=%d avg_power_W=%.3f\n",
                    n, sum_ma / n, min_ma, max_ma, sum_w / n
            } else {
                print "samples=0 (no numeric voltage/amperage; check AppleSmartBattery fields)"
            }
            if (raw_first_set && raw_n > 1)
                printf "raw_capacity_first=%d raw_capacity_last=%d delta=%d\n",
                    raw_first, raw_last, raw_last - raw_first
        }' "$tmp_csv"
fi

emit_snapshot "after"
