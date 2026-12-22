#!/bin/bash
# SPDX-License-Identifier: MIT
# Read-only VPU/VideoToolbox evidence collector for issue #41. Run on the Yoga.
set -u
echo "== sysctls =="
sysctl debug.x1e_vpu_status debug.x1e_vtpv_status 2>/dev/null || true
echo "== decoder daemon marker =="
ls -l /private/var/db/x1e-vtpv-disabled /private/var/db/x1e-vtpv-dec-disabled 2>/dev/null || true
ps ax -o pid,pcpu,comm | grep -E 'x1e-vt-encoderd|WallpaperAerialsExtension' | grep -v grep || true
echo "== recent daemon errors/counters =="
grep -aE 'decOpen failed|dfrm reject|parseFdsParam|Dbuf failed|decEmit failed|DEC no CLOSE' /var/log/x1e-vt-encoderd.log 2>/dev/null | tail -40 || true
echo "== VT-DS -12903 count (this boot) =="
log show --last boot --style compact --predicate 'eventMessage CONTAINS "VT-DS" AND eventMessage CONTAINS "-12903"' 2>/dev/null | wc -l || true
echo "== diagnostic note =="
echo "dec is the decoded-frame counter; decOk is the D0 self-test flag (not a decode success count)."
echo "If dec does not grow across a decode run and the daemon log shows q=8/decOpen failed, hardware HEVC decode is stalling on the VPU33 HFI path."
echo "Mitigation for a controlled test (requires reboot/restart and user approval):"
echo "  sudo touch /private/var/db/x1e-vtpv-dec-disabled   # disables paravirt decoder, uses Apple software fallback"
echo "  rollback: sudo rm /private/var/db/x1e-vtpv-dec-disabled"
