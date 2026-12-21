#!/bin/bash
# SPDX-License-Identifier: MIT
# Read-only audio cold-start collector for the Yoga; complements audio_route_check.py.
set -u
echo "== sysctls =="
sysctl debug.x1e_adsp_pas debug.x1e_audio_status debug.x1e_audio_ctrl 2>/dev/null || true
echo "== boot daemon log =="
tail -40 /private/var/log/x1e-audio.log 2>/dev/null || true
echo "== HAL and coreaudiod processes =="
ps ax -o pid,pcpu,comm | grep -E 'coreaudiod|x1e-audio' | grep -v grep || true
echo "== HAL files =="
ls -ld /Library/Audio/Plug-Ins/HAL/X1EAudio.driver /Library/LaunchDaemons/org.x1e.audio.plist /usr/local/libexec/x1e-audio-boot.sh 2>/dev/null || true
echo "== expected =="
echo "debug.x1e_adsp_pas=12, debug.x1e_audio_status st=70 hal=1, spk(ok=1) mic(ok=1)"
