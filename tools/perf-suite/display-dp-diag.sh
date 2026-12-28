#!/bin/bash
# SPDX-License-Identifier: MIT
# Read-only external DP / display-geometry diagnostic for #36/#39 (YGAP-13).
# Run on the Yoga; never writes ESP, ADT, NVRAM, boot settings or sysctls.
# Redacts serials/UUIDs from display output. Pair with physical mirror/extend checks.
set -u
echo "== version/time =="
sw_vers 2>/dev/null || true
date -u 2>/dev/null || true
echo "== DPU/DCP sysctls =="
sysctl debug.x1e_dp0_status debug.x1e_dp_extend debug.x1e_dp0_mirror_opt debug.x1e_dp0_auto 2>/dev/null || true
echo "== external geometry/counters =="
ioreg -l -w0 2>/dev/null | grep -E '"(X1EExternal[A-Za-z0-9]*|X1EDpuFlip[A-Za-z0-9]*|X1EExternalGeometry)" = ' \
  | sed -E 's/(Serial|serial|UUID|uuid)[^ ,;]*/<redacted>/g' | head -30 || true
echo "== displays (redacted) =="
system_profiler SPDisplaysDataType 2>/dev/null \
  | grep -E '^[[:space:]]*[^:]+:$|Resolution:|UI Looks like:|Mirror:|Online:|Main Display:|Display Type:|Connection Type:' \
  | grep -vE 'Chipset Model|Type:|Bus:' \
  | sed -E 's/.*(Serial Number|Serial|UUID).*/<redacted>/g' | head -60 || true
echo "== cursor/WindowServer recent log counts (5m) =="
log show --last 5m --style compact --predicate 'process == "WindowServer" AND (eventMessage CONTAINS "Invalid event type" OR eventMessage CONTAINS "set_cursor_surface" OR eventMessage CONTAINS "Cursor disabled")' 2>/dev/null \
  | awk -F'Invalid event type: ' 'NF>1 {counts[$2]++} END {for (k in counts) printf "invalid_event_type=%s count=%d\n", k, counts[k]}' \
  | head -20 || true
echo "== manual physical checks =="
cat <<'EOF'
Mirror mode: expect external 4K full content (no centered 1:1 2944x1840/crop), internal
UI Looks like 1920x1080 @ 90Hz, accurate click on close button/target on both displays.
Extend mode: expect exactly two independent displays (no double extend); repeat mirror
<-> extend and unplug/replug. Note X1EExternalFetch=Yes, monotonic X1EDpuFlips, no sustained
fallback, and no white line. Cursor A/B: debug.x1e_dp0_mirror_opt=0x2bd300 disables kMirOptCursor.
For #39 type-11 noise: compare WindowServer invalid event counts with/without external display;
stock macOS logs type-29 from the same class, so do not treat type-11 alone as digitizer failure.
EOF
