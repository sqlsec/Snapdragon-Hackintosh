#!/bin/sh
# SPDX-License-Identifier: MIT
# Boot-time bring-up for X1E AudioReach + SoundWire + CoreAudio HAL.
# The deployed TOML omits x1e-adsp-pas=2 / x1e-audio=3 (kernel default audio
# mode is 1 = dormant); this daemon performs the same steps at every boot:
#   1) load full ADSP PAS (debug.x1e_adsp_pas=2) and wait for st=12 (GLINK up)
#   2) wait for adsp_apps GPR probe reply
#   3) trigger AudioReach/SoundWire bring-up (debug.x1e_audio_ctrl=50) -> st=70
#   4) if the CoreAudio HAL did not attach yet, restart coreaudiod once.
set -u

PATH=/usr/bin:/bin:/usr/sbin:/sbin:/usr/local/bin
LOG=/private/var/log/x1e-audio.log
exec >>"$LOG" 2>&1

sysctl_n() { /usr/sbin/sysctl -n "$1" 2>/dev/null; }
log() { printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$*"; }

log "=== x1e-audio-boot start ==="

# Wait for the GopDisplay/audio sysctls to register during early boot.
adsp=""
i=0
while [ "$i" -lt 30 ]; do
    adsp=$(sysctl_n debug.x1e_adsp_pas)
    [ -n "$adsp" ] && break
    i=$((i + 1))
    sleep 1
done
if [ -z "$adsp" ]; then
    log "debug.x1e_adsp_pas unavailable; giving up"
    exit 1
fi

if [ "$adsp" -lt 12 ] 2>/dev/null; then
    log "triggering ADSP PAS (x1e_adsp_pas=2), current st=$adsp"
    /usr/sbin/sysctl -w debug.x1e_adsp_pas=2 >/dev/null 2>&1 || true
    i=0
    while [ "$i" -lt 45 ]; do
        sleep 1
        adsp=$(sysctl_n debug.x1e_adsp_pas)
        log "ADSP PAS st=$adsp"
        [ "$adsp" -ge 12 ] 2>/dev/null && break
        [ "$adsp" -lt 0 ] 2>/dev/null && { log "ADSP PAS failed"; exit 1; }
        i=$((i + 1))
    done
fi
if ! [ "$adsp" -ge 12 ] 2>/dev/null; then
    log "ADSP PAS timeout (st=$adsp)"
    exit 1
fi

# Wait until adsp_apps GLINK has answered its first GPR probe (rx >= 1).
status=$(sysctl_n debug.x1e_audio_status)
i=0
while [ "$i" -lt 15 ]; do
    rx=$(printf '%s' "$status" | sed -n 's/.* gpr(rx=\([0-9][0-9]*\),.*/\1/p')
    [ -n "$rx" ] && [ "$rx" -ge 1 ] 2>/dev/null && break
    sleep 1
    status=$(sysctl_n debug.x1e_audio_status)
    i=$((i + 1))
done

bring_up_ok=0
case "$status" in
    *" st=70 "*) bring_up_ok=1 ;;
esac
attempt=1
while [ "$bring_up_ok" -eq 0 ] && [ "$attempt" -le 2 ]; do
    log "triggering AudioReach bring-up (audio_ctrl=50), attempt=$attempt"
    /usr/sbin/sysctl -w debug.x1e_audio_ctrl=50 >/dev/null 2>&1 || true
    i=0
    while [ "$i" -lt 40 ]; do
        sleep 1
        status=$(sysctl_n debug.x1e_audio_status)
        st=$(printf '%s' "$status" | sed -n 's/.* st=\([-0-9][0-9]*\) .*/\1/p')
        log "audio st=$st"
        if [ "$st" = "70" ]; then
            bring_up_ok=1
            break
        fi
        case "$st" in
            -*) break ;;
        esac
        i=$((i + 1))
    done
    attempt=$((attempt + 1))
    [ "$bring_up_ok" -eq 0 ] && sleep 3
done

if [ "$bring_up_ok" -ne 1 ]; then
    log "audio bring-up failed; last status: $status"
    exit 1
fi

hal=$(printf '%s' "$status" | sed -n 's/.* hal=\([0-9][0-9]*\) .*/\1/p')
if [ "${hal:-0}" = "0" ]; then
    log "restarting coreaudiod so X1EAudioHAL attaches to X1EAudio"
    /bin/launchctl kickstart -k system/com.apple.audio.coreaudiod >/dev/null 2>&1 || true
    sleep 3
    status=$(sysctl_n debug.x1e_audio_status)
    hal=$(printf '%s' "$status" | sed -n 's/.* hal=\([0-9][0-9]*\) .*/\1/p')
fi

log "done: hal=${hal:-?} status=$status"
exit 0
