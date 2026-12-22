#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Roll back a YogaStatus installation: restore .old-YYYYMMDD paths when present, else remove new files.
# Run as root on the YOGA: sudo tools/macos/yogastatus/rollback-yogastatus-macos.sh [YYYYMMDD]
set -euo pipefail
DATE="${1:-$(date +%Y%m%d)}"
APP=/Applications/YogaStatus.app
PROFILE_DIR="/Library/Application Support/YogaStatus"
LA=/Library/LaunchAgents/org.x1e.status.plist
pkill -x YogaStatus 2>/dev/null || true

if [ -d "$APP.old-$DATE" ]; then
  rm -rf "$APP"
  mv "$APP.old-$DATE" "$APP"
  echo "APP_RESTORED=$APP.old-$DATE"
else
  rm -rf "$APP"
  echo "APP_REMOVED=$APP"
fi
if [ -d "$PROFILE_DIR.old-$DATE" ]; then
  rm -rf "$PROFILE_DIR"
  mv "$PROFILE_DIR.old-$DATE" "$PROFILE_DIR"
  echo "PROFILE_RESTORED=$PROFILE_DIR.old-$DATE"
else
  rm -rf "$PROFILE_DIR"
  echo "PROFILE_REMOVED=$PROFILE_DIR"
fi
if [ -f "$LA.old-$DATE" ]; then
  mv "$LA.old-$DATE" "$LA"
  echo "LAUNCHAGENT_RESTORED=$LA.old-$DATE"
else
  rm -f "$LA"
  echo "LAUNCHAGENT_REMOVED=$LA"
fi
echo "YOGASTATUS_ROLLED_BACK date=$DATE"
