#!/usr/bin/env bash
# Copy UniXNU + DarwinBoot + the kernel collection onto the ESP from Linux on the Yoga, and arm a one-shot BootNext.
# It never touches BootOrder, firmware partitions, or files outside <ESP>/EFI/UniXNU/ (which it backs up first).
#
# Usage:
#   sudo tools/deploy-esp.sh [--esp /boot] [--no-bootnext] [--no-prev] [--kc-profile legacy|26C60|26C60-control]
#   sudo tools/deploy-esp.sh --promote-prev [--esp /boot]
#   sudo tools/deploy-esp.sh --rollback [backup-dir] [--esp /boot] [--no-bootnext]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
EFI_OUT="$ROOT/build/efi"
KC_OUT="$EFI_OUT"
ESP=""
BOOTNEXT=1
ROTATE_PREV=1
MODE="deploy"
ROLLBACK_SRC=""
ALLOW_NONROOT="${X1E_DEPLOY_ALLOW_NONROOT:-0}"

while [ $# -gt 0 ]; do
  case "$1" in
    --kc-profile)
      case "$2" in
        legacy) KC_OUT="$EFI_OUT" ;;
        26C60|26C60-control) KC_OUT="$ROOT/build/xnu-x1e/$2/efi" ;;
        *) echo "Unknown KC profile: $2" >&2; exit 2 ;;
      esac
      shift 2 ;;
    --esp) ESP="$2"; shift 2 ;;
    --no-bootnext) BOOTNEXT=0; shift ;;
    --no-prev) ROTATE_PREV=0; shift ;;
    --promote-prev) MODE="promote-prev"; BOOTNEXT=0; shift ;;
    --rollback)
      MODE="rollback"
      if [ $# -ge 2 ] && [[ "$2" != --* ]]; then
        ROLLBACK_SRC="$2"; shift 2
      else
        shift
      fi ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
  esac
done

sha256_file() {
  if command -v sha256sum >/dev/null 2>&1; then
    sha256sum < "$1" | awk '{print $1}'
  else
    shasum -a 256 < "$1" | awk '{print $1}'
  fi
}

free_bytes_at() {
  python3 -c 'import os, sys; st = os.statvfs(sys.argv[1]); print(st.f_bavail * st.f_frsize)' "$1"
}

dir_bytes() {
  python3 -c 'import os, sys; print(sum(os.path.getsize(p) for p in sys.argv[1:] if os.path.isfile(p)))' "$@"
}

sync_prev_menu_entry() {
  local toml="$1"
  local prev_kc="$2"
  [ -f "$prev_kc" ] || return 0
  python3 - "$toml" << 'PYEOF'
import pathlib, re, sys
p = pathlib.Path(sys.argv[1])
text = p.read_text(encoding="utf-8")
if re.search(r'(?m)^id\s*=\s*"macos-prev"\s*$', text):
    sys.exit(0)
m = re.search(r'\[\[entry\]\]\s*\nid\s*=\s*"macos-safe".*?args\s*=\s*"([^"]+)"', text, re.S)
args = m.group(1) if m else "-v vc-text=1 cpus=12 sheng-smp=1 rootauth=0 amfi_get_out_of_my_way=1 lp-sip0=2050 droidvm-display-hz=60 droidvm-timebase-hz=24000000 x1e-panic-wait=25 x1e-psci-osi=0"
block = (
    '\n# Previous verified kernel collection rotated into Payloads.prev/ by deploy-esp.sh.\n'
    '[[entry]]\n'
    'id = "macos-prev"\n'
    'title = "macOS 27 (previous kernel, rollback)"\n'
    'type = "xnu"\n'
    'path = "Payloads.prev/kc-x1e.macho"\n'
    f'args = "{args}"\n'
    'enabled = true\n'
)
p.write_text(text.rstrip() + "\n" + block, encoding="utf-8")
PYEOF
  python3 "$ROOT/tools/check-bootargs-len.py" "$toml"
}

rotate_live_to_prev() {
  local dst="$1"
  local live="$dst/Payloads"
  local prev="$dst/Payloads.prev"
  [ -s "$live/kc-x1e.macho" ] || return 0
  local sidecars=(kc-x1e.macho kc-x1e.macho.adt kc-x1e.macho.trustcache kc-x1e.macho.gpuaddon)
  local live_files=()
  for f in "${sidecars[@]}"; do
    [ -f "$live/$f" ] && live_files+=("$live/$f")
  done
  local need free
  need=$(dir_bytes "${live_files[@]}")
  free=$(free_bytes_at "$ESP")
  if [ "$free" -le $((need + 8 * 1048576)) ]; then
    echo "warning: skipping Payloads.prev rotation (need $((need / 1048576)) MiB + 8 MiB headroom, free $((free / 1048576)) MiB)" >&2
    return 1
  fi
  mkdir -p "$prev"
  rm -f "$prev/kc-x1e.macho.gpuaddon"
  for f in "${sidecars[@]}"; do
    if [ -f "$live/$f" ]; then
      install -m 644 "$live/$f" "$prev/$f"
      local sh1 sh2
      sh1=$(sha256_file "$live/$f")
      sh2=$(sha256_file "$prev/$f")
      [ "$sh1" = "$sh2" ] || { echo "SHA-256 mismatch rotating $f to Payloads.prev" >&2; exit 1; }
    fi
  done
  echo "rotated Payloads/kc-x1e.macho* -> Payloads.prev/ (SHA-256 verified)"
}

arm_bootnext() {
  [ "$BOOTNEXT" = 1 ] || return 0
  command -v efibootmgr >/dev/null || { echo "install efibootmgr to arm BootNext" >&2; exit 1; }
  local NUM
  NUM=$(efibootmgr -v | awk 'tolower($0) ~ /\\efi\\unixnu\\unixnu.efi/ {sub(/^Boot/, "", $1); sub(/\*.*/, "", $1); print $1; exit}')
  if [ -z "$NUM" ]; then
    local SRC DISK PART
    SRC=$(findmnt -no SOURCE "$ESP")
    DISK="/dev/$(lsblk -no PKNAME "$SRC")"
    PART=$(cat "/sys/class/block/$(basename "$SRC")/partition")
    # --create-only: add the entry WITHOUT putting it into BootOrder
    efibootmgr --create-only --disk "$DISK" --part "$PART" --label "UniXNU (macOS)" --loader '\EFI\UniXNU\UniXNU.efi' >/dev/null
    NUM=$(efibootmgr -v | awk 'tolower($0) ~ /\\efi\\unixnu\\unixnu.efi/ {sub(/^Boot/, "", $1); sub(/\*.*/, "", $1); print $1; exit}')
  fi
  efibootmgr --bootnext "$NUM" >/dev/null
  echo "BootNext=$NUM (one shot). BootOrder unchanged: $(efibootmgr | awk '/^BootOrder/ {print $2}')"
}

if [ "$ALLOW_NONROOT" != "1" ]; then
  [ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
fi
if [ -z "$ESP" ]; then
  for c in /boot /efi /boot/efi; do
    if mountpoint -q "$c" && [ "$(findmnt -no FSTYPE "$c")" = vfat ] && [ -d "$c/EFI" ]; then ESP="$c"; break; fi
  done
fi
[ -n "$ESP" ] && [ -d "$ESP/EFI" ] || { echo "ESP not found; pass --esp <mountpoint>" >&2; exit 1; }

DST="$ESP/EFI/UniXNU"

if [ "$MODE" = "promote-prev" ]; then
  [ -s "$DST/Payloads/kc-x1e.macho" ] || { echo "no live Payloads/kc-x1e.macho in $DST" >&2; exit 1; }
  rotate_live_to_prev "$DST"
  [ -f "$DST/unixnu.toml" ] && sync_prev_menu_entry "$DST/unixnu.toml" "$DST/Payloads.prev/kc-x1e.macho"
  sync
  echo "PROMOTE_PREV_OK"
  exit 0
fi

if [ "$MODE" = "rollback" ]; then
  sidecars=(kc-x1e.macho kc-x1e.macho.adt kc-x1e.macho.trustcache kc-x1e.macho.gpuaddon)
  if [ -n "$ROLLBACK_SRC" ]; then
    [ -d "$ROLLBACK_SRC" ] || { echo "rollback backup dir not found: $ROLLBACK_SRC" >&2; exit 1; }
    [ -s "$ROLLBACK_SRC/Payloads/kc-x1e.macho" ] || { echo "invalid backup dir (missing Payloads/kc-x1e.macho): $ROLLBACK_SRC" >&2; exit 1; }
    mkdir -p "$DST/Drivers" "$DST/Payloads"
    for rel in UniXNU.efi Drivers/DarwinBoot.efi unixnu.toml; do
      if [ -f "$ROLLBACK_SRC/$rel" ]; then
        install -m 644 "$ROLLBACK_SRC/$rel" "$DST/$rel"
        [ "$(sha256_file "$ROLLBACK_SRC/$rel")" = "$(sha256_file "$DST/$rel")" ] || { echo "SHA-256 mismatch restoring $rel" >&2; exit 1; }
      fi
    done
    rm -f "$DST/Payloads/kc-x1e.macho.gpuaddon"
    for f in "${sidecars[@]}"; do
      if [ -f "$ROLLBACK_SRC/Payloads/$f" ]; then
        install -m 644 "$ROLLBACK_SRC/Payloads/$f" "$DST/Payloads/$f"
        [ "$(sha256_file "$ROLLBACK_SRC/Payloads/$f")" = "$(sha256_file "$DST/Payloads/$f")" ] || { echo "SHA-256 mismatch restoring $f" >&2; exit 1; }
      fi
    done
    sync
    echo "ROLLBACK_OK from backup $ROLLBACK_SRC (SHA-256 verified)"
  else
    [ -s "$DST/Payloads.prev/kc-x1e.macho" ] || { echo "no Payloads.prev/kc-x1e.macho in $DST; pass an explicit backup dir" >&2; exit 1; }
    mkdir -p "$DST/Payloads"
    rm -f "$DST/Payloads/kc-x1e.macho.gpuaddon"
    for f in "${sidecars[@]}"; do
      if [ -f "$DST/Payloads.prev/$f" ]; then
        install -m 644 "$DST/Payloads.prev/$f" "$DST/Payloads/$f"
        [ "$(sha256_file "$DST/Payloads.prev/$f")" = "$(sha256_file "$DST/Payloads/$f")" ] || { echo "SHA-256 mismatch restoring $f" >&2; exit 1; }
      fi
    done
    sync
    echo "ROLLBACK_OK from $DST/Payloads.prev (SHA-256 verified)"
  fi
  arm_bootnext
  exit 0
fi

payloads=(kc-x1e.macho kc-x1e.macho.adt kc-x1e.macho.trustcache)
if [[ -f "$KC_OUT/kc-x1e.macho.gpuaddon" || "$KC_OUT" != "$EFI_OUT" ]]; then
  payloads+=(kc-x1e.macho.gpuaddon)
fi
sources=("$EFI_OUT/UniXNU.efi" "$EFI_OUT/DarwinBoot.efi" "${payloads[@]/#/$KC_OUT/}")
for f in "${sources[@]}"; do
  [ -s "$f" ] || { echo "missing or empty $f (build it first)" >&2; exit 1; }
done
python3 "$ROOT/tools/check-bootargs-len.py" "$ROOT/config/unixnu.toml"
TOTAL=$(dir_bytes "${sources[@]}")
FREE=$(free_bytes_at "$ESP")
echo "ESP $ESP: need $((TOTAL / 1048576)) MiB, free $((FREE / 1048576)) MiB"
[ "$FREE" -gt $((TOTAL + 8 * 1048576)) ] || { echo "not enough space on the ESP" >&2; exit 1; }

if [ -d "$DST" ]; then
  BK_BASE="$ROOT/build/esp-backup/UniXNU-$(date +%Y%m%d-%H%M%S)"
  BK="$BK_BASE"
  BK_SEQ=0
  while [ -e "$BK" ]; do
    BK_SEQ=$((BK_SEQ + 1))
    BK="${BK_BASE}-${BK_SEQ}"
  done
  mkdir -p "$BK"; cp -a "$DST/." "$BK/"; echo "backed up $DST -> $BK"
  if [ "$ROTATE_PREV" = "1" ] && [ -s "$DST/Payloads/kc-x1e.macho" ]; then
    # Only rotate when installing a genuinely different KC (preserve existing verified fallback across retries)
    if [ "$(sha256_file "$DST/Payloads/kc-x1e.macho")" != "$(sha256_file "$KC_OUT/kc-x1e.macho")" ]; then
      rotate_live_to_prev "$DST" || true
    fi
  fi
fi
mkdir -p "$DST/Drivers" "$DST/Payloads"
install -m 644 "$EFI_OUT/UniXNU.efi" "$DST/UniXNU.efi"
install -m 644 "$EFI_OUT/DarwinBoot.efi" "$DST/Drivers/DarwinBoot.efi"
rm -f "$DST/Payloads/kc-x1e.macho.gpuaddon"
for f in "${payloads[@]}"; do
  install -m 644 "$KC_OUT/$f" "$DST/Payloads/$f"
done
install -m 644 "$ROOT/config/unixnu.toml" "$DST/unixnu.toml"
sync_prev_menu_entry "$DST/unixnu.toml" "$DST/Payloads.prev/kc-x1e.macho"
sync
targets=("$DST/UniXNU.efi" "$DST/Drivers/DarwinBoot.efi" "${payloads[@]/#/$DST/Payloads/}")
for i in "${!sources[@]}"; do
  src_hash=$(sha256_file "${sources[i]}")
  dst_hash=$(sha256_file "${targets[i]}")
  [[ "$src_hash" == "$dst_hash" ]] || { echo "SHA-256 mismatch: ${targets[i]}" >&2; exit 1; }
done
echo "SHA-256 verified"

arm_bootnext
if [ "$BOOTNEXT" = 1 ]; then
  echo "Reboot to start macOS; the next boot after that returns to your normal OS."
fi
