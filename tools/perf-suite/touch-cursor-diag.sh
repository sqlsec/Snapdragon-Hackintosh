#!/bin/bash
# SPDX-License-Identifier: MIT
# Read-only touch/cursor evidence collector for issue #39. Run on the Yoga.
set -u
echo "== bootargs =="
sysctl -n kern.bootargs 2>/dev/null || true
echo "== related sysctls =="
sysctl debug.x1e_dp0_status 2>/dev/null || true
sysctl debug.x1e_dp0_mirror_opt debug.x1e_dp_extend 2>/dev/null || true
echo "== HID/display registry =="
ioreg -r -c SnapI2CHIDDevice -l 2>/dev/null | grep -E 'Product|Vendor|touch|Report|Display' | head -40 || true
ioreg -r -c AppleMultitouchDevice -l 2>/dev/null | grep -E 'Product|Vendor|Location' | head -20 || true
echo "== WindowServer/Touch/Cursor log counts (this boot) =="
log show --last boot --style compact --predicate 'process == "WindowServer" AND eventMessage CONTAINS "Invalid event type"' 2>/dev/null | awk -F'Invalid event type: ' 'NF>1 {print $2}' | sort | uniq -c | sort -nr | head -20 || true
log show --last boot --style compact --predicate 'eventMessage CONTAINS "Cursor disabled" OR eventMessage CONTAINS "set_cursor_surface"' 2>/dev/null | tail -20 || true
log show --last boot --style compact --predicate 'eventMessage CONTAINS "SID: 0x0" OR eventMessage CONTAINS "buffer->fClientTask = 0x0"' 2>/dev/null | wc -l || true
echo "== note =="
echo "On stock macOS 27.3 26C62 the same WSHIDDisplayEventListener logs 'Invalid event type: 29';"
echo "this is a SkyLight log-noise bug and does not mean the digitizer is rejected. Compare with"
echo "BackBoard touch logs; if cursor surface failures persist, A/B the external DP cursor layer"
echo "with debug.x1e_dp0_mirror_opt=0x2bd300 (disable kMirOptCursor, external-only) and x1e-touch-native=2/1 via TOML."
