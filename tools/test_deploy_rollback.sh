#!/usr/bin/env bash
# Host self-test for tools/deploy-esp.sh (A/B Payloads.prev rotation & --rollback)
# and tools/perf-suite/watchdog-and-rollback.sh syntax. Operates only on a temp dir.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"

bash -n "$ROOT/tools/deploy-esp.sh"
bash -n "$ROOT/tools/perf-suite/watchdog-and-rollback.sh"
python3 "$ROOT/tools/test_check_bootargs_len.py"

TMP="$(mktemp -d)"
cleanup() { rm -rf "$TMP"; }
trap cleanup EXIT

FAKE_ROOT="$TMP/repo"
mkdir -p "$FAKE_ROOT/tools" "$FAKE_ROOT/config" "$FAKE_ROOT/build/efi" "$TMP/esp/EFI"
cp "$ROOT/tools/deploy-esp.sh" "$FAKE_ROOT/tools/deploy-esp.sh"
cp "$ROOT/tools/check-bootargs-len.py" "$FAKE_ROOT/tools/check-bootargs-len.py"
cp "$ROOT/config/unixnu.toml" "$FAKE_ROOT/config/unixnu.toml"
chmod +x "$FAKE_ROOT/tools/deploy-esp.sh"

# Seed fake v1 build outputs
printf 'UNIXNU-V1'     > "$FAKE_ROOT/build/efi/UniXNU.efi"
printf 'DARWINBOOT-V1' > "$FAKE_ROOT/build/efi/DarwinBoot.efi"
printf 'KC-V1-PAYLOAD' > "$FAKE_ROOT/build/efi/kc-x1e.macho"
printf 'ADT-V1'        > "$FAKE_ROOT/build/efi/kc-x1e.macho.adt"
printf 'TC-V1'         > "$FAKE_ROOT/build/efi/kc-x1e.macho.trustcache"
printf 'ADDON-V1'      > "$FAKE_ROOT/build/efi/kc-x1e.macho.gpuaddon"

# 1. Initial deploy (v1)
X1E_DEPLOY_ALLOW_NONROOT=1 bash "$FAKE_ROOT/tools/deploy-esp.sh" --esp "$TMP/esp" --no-bootnext >/dev/null
grep -q 'KC-V1-PAYLOAD' "$TMP/esp/EFI/UniXNU/Payloads/kc-x1e.macho"
[ ! -e "$TMP/esp/EFI/UniXNU/Payloads.prev/kc-x1e.macho" ]

# 2. Deploy v2 -> auto-rotates v1 into Payloads.prev/ and adds macos-prev entry
printf 'KC-V2-PAYLOAD' > "$FAKE_ROOT/build/efi/kc-x1e.macho"
printf 'ADT-V2'        > "$FAKE_ROOT/build/efi/kc-x1e.macho.adt"
printf 'TC-V2'         > "$FAKE_ROOT/build/efi/kc-x1e.macho.trustcache"
rm -f "$FAKE_ROOT/build/efi/kc-x1e.macho.gpuaddon"
X1E_DEPLOY_ALLOW_NONROOT=1 bash "$FAKE_ROOT/tools/deploy-esp.sh" --esp "$TMP/esp" --no-bootnext >/dev/null

grep -q 'KC-V2-PAYLOAD' "$TMP/esp/EFI/UniXNU/Payloads/kc-x1e.macho"
[ ! -e "$TMP/esp/EFI/UniXNU/Payloads/kc-x1e.macho.gpuaddon" ]
grep -q 'KC-V1-PAYLOAD' "$TMP/esp/EFI/UniXNU/Payloads.prev/kc-x1e.macho"
grep -q 'ADDON-V1'      "$TMP/esp/EFI/UniXNU/Payloads.prev/kc-x1e.macho.gpuaddon"
grep -q 'id = "macos-prev"' "$TMP/esp/EFI/UniXNU/unixnu.toml"
python3 "$FAKE_ROOT/tools/check-bootargs-len.py" "$TMP/esp/EFI/UniXNU/unixnu.toml" >/dev/null

# 3. Retry deploy of identical v2 MUST NOT overwrite verified v1 in Payloads.prev
X1E_DEPLOY_ALLOW_NONROOT=1 bash "$FAKE_ROOT/tools/deploy-esp.sh" --esp "$TMP/esp" --no-bootnext >/dev/null
grep -q 'KC-V1-PAYLOAD' "$TMP/esp/EFI/UniXNU/Payloads.prev/kc-x1e.macho"

# 4. Rollback from Payloads.prev restores v1 (including sidecar gpuaddon)
X1E_DEPLOY_ALLOW_NONROOT=1 bash "$FAKE_ROOT/tools/deploy-esp.sh" --rollback --esp "$TMP/esp" --no-bootnext >/dev/null
grep -q 'KC-V1-PAYLOAD' "$TMP/esp/EFI/UniXNU/Payloads/kc-x1e.macho"
grep -q 'ADDON-V1'      "$TMP/esp/EFI/UniXNU/Payloads/kc-x1e.macho.gpuaddon"

# 5. Rollback from explicit ESP backup dir restores v2 cleanly
LATEST_BK=$(ls -1dt "$FAKE_ROOT/build/esp-backup"/UniXNU-* | head -n 1)
X1E_DEPLOY_ALLOW_NONROOT=1 bash "$FAKE_ROOT/tools/deploy-esp.sh" --rollback "$LATEST_BK" --esp "$TMP/esp" --no-bootnext >/dev/null
grep -q 'KC-V2-PAYLOAD' "$TMP/esp/EFI/UniXNU/Payloads/kc-x1e.macho"
[ ! -e "$TMP/esp/EFI/UniXNU/Payloads/kc-x1e.macho.gpuaddon" ]

# 6. --promote-prev snapshots current live (v2) to Payloads.prev
X1E_DEPLOY_ALLOW_NONROOT=1 bash "$FAKE_ROOT/tools/deploy-esp.sh" --promote-prev --esp "$TMP/esp" >/dev/null
grep -q 'KC-V2-PAYLOAD' "$TMP/esp/EFI/UniXNU/Payloads.prev/kc-x1e.macho"

echo "test_deploy_rollback: ALL PASSED"
