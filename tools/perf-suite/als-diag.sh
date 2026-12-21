#!/bin/bash
# SPDX-License-Identifier: MIT
# Read-only ambient-light / SNS status collector for YGAP-04 (issue #31/#12).
# Optional --enable writes only kernel debug sysctls (no disk/ESP/Data writes; reboot clears them).
set -u

ENABLE=0
WAIT_S=3
for arg in "$@"; do
    case "$arg" in
        --enable) ENABLE=1 ;;
        --wait=*) WAIT_S="${arg#--wait=}" ;;
        -h|--help)
            echo "usage: $0 [--enable] [--wait=SECONDS]"
            echo "  no flags: read-only status dump"
            echo "  --enable: start QRTR probe, FastRPC sensor file service and SNS ALS subscription via debug sysctls"
            exit 0 ;;
        *) echo "unknown argument: $arg" >&2; exit 2 ;;
    esac
done

status() {
    echo "== $1 =="
    shift
    for key in "$@"; do
        printf '%-34s ' "$key"
        sysctl -n "debug.$key" 2>/dev/null || echo 'unavailable'
    done
}

dump_status() {
    status "FastRPC / QRTR / SNS" x1e_fastrpc_status x1e_qrtr_services x1e_sns_status
    status "ALS HID device" x1e_als_status
    echo "== HID ALS service =="
    ioreg -r -c AppleHIDALSDevice -l 2>/dev/null | grep -E 'Product|VendorID|Location|Reports|Lux|Illuminance' | head -30 || true
    echo "== CoreBrightness auto-brightness availability (if present) =="
    defaults read com.apple.CoreBrightness 2>/dev/null | grep -E 'AutoBrightness|CBAutoBrightnessAvailable|ColorSupport' | head -20 || true
}

dump_status
if [ "$ENABLE" -ne 1 ]; then
    cat <<'EOF'

Read-only mode. To enable from a root shell without changing boot args:
  sudo sysctl -w debug.x1e_qrtr_probe=1          # ADSP QRTR/SNS remotes
  # wait until debug.x1e_qrtr_services lists 0x190
  sudo sysctl -w debug.x1e_fastrpc_start=1       # sensor_pd apps_std file service
  # wait until debug.x1e_fastrpc_status shows run=1 open=1
  sudo sysctl -w debug.x1e_sns_probe=1           # SUID lookup + ambient_light/color on-change subscription
  # wait 2-5 s, then re-run: sudo bash tools/perf-suite/als-diag.sh
  # expect x1e_als_status ... reports>0 and x1e_sns_status ... als=1 alsEv>0
  # optional curve check without changing real light:
  sudo sysctl -w debug.x1e_als_inject=120        # deliver one 120 lux sample to CoreBrightness
EOF
    exit 0
fi

if [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: --enable needs root (sudo). No sysctl was written." >&2
    exit 1
fi

echo "== enabling QRTR probe =="
sysctl -w debug.x1e_qrtr_probe=1 || exit 1
for _ in $(seq 1 20); do
    if sysctl -n debug.x1e_qrtr_services 2>/dev/null | grep -qi '0x190\|190'; then break; fi
    sleep 0.25
done
sysctl -n debug.x1e_qrtr_services 2>/dev/null || true

echo "== enabling FastRPC sensor file service =="
sysctl -w debug.x1e_fastrpc_start=1 || exit 1
for _ in $(seq 1 20); do
    if sysctl -n debug.x1e_fastrpc_status 2>/dev/null | grep -q 'run=1.*open=1'; then break; fi
    sleep 0.25
done
sysctl -n debug.x1e_fastrpc_status 2>/dev/null || true

echo "== enabling SNS ALS subscription =="
sysctl -w debug.x1e_sns_probe=1 || exit 1
sleep "$WAIT_S"
dump_status
