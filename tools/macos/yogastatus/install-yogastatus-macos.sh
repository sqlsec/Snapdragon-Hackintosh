#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Install YogaStatus.app, its YOGA 83ED profile and Aqua LaunchAgent on macOS.
# Run as root on the YOGA: sudo tools/macos/yogastatus/install-yogastatus-macos.sh [BUILD_DIR]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
WORK="${1:-$ROOT/build/yogastatus}"
if [ -d "$WORK/install/Applications/YogaStatus.app" ]; then
  APP_SRC="$WORK/install/Applications/YogaStatus.app"
elif [ -d "$WORK/YogaStatus.app" ]; then
  APP_SRC="$WORK/YogaStatus.app"
else
  echo "missing built YogaStatus.app in $WORK; run tools/macos/build-yogastatus-macos.sh $WORK" >&2
  exit 1
fi
PROFILE_SRC="$ROOT/boards/yoga-83ed.status-profile.json5"
PLIST_SRC="$ROOT/tools/macos/yogastatus/org.x1e.status.plist"
DATE="$(date +%Y%m%d)"
APP=/Applications/YogaStatus.app
PROFILE_DIR="/Library/Application Support/YogaStatus"
LA=/Library/LaunchAgents/org.x1e.status.plist

if [ -d "$APP" ] && [ ! -e "$APP.old-$DATE" ]; then mv "$APP" "$APP.old-$DATE"; fi
if [ -d "$PROFILE_DIR" ] && [ ! -e "$PROFILE_DIR.old-$DATE" ]; then mv "$PROFILE_DIR" "$PROFILE_DIR.old-$DATE"; fi
if [ -f "$LA" ] && [ ! -e "$LA.old-$DATE" ]; then cp -p "$LA" "$LA.old-$DATE"; fi
pkill -x YogaStatus 2>/dev/null || true

install -d -o root -g wheel -m 755 /Applications /Library/LaunchAgents
install -d -o root -g wheel -m 755 "$PROFILE_DIR"
rm -rf "$APP"
ditto "$APP_SRC" "$APP"
chown -R root:wheel "$APP"
chmod -R go-w "$APP"
codesign --verify --deep --strict "$APP"
plutil -lint "$APP/Contents/Info.plist" >/dev/null
install -o root -g wheel -m 644 "$PROFILE_SRC" "$PROFILE_DIR/profile.json5"
install -o root -g wheel -m 644 "$ROOT/NOTICE" "$PROFILE_DIR/NOTICE"
install -o root -g wheel -m 644 "$PLIST_SRC" "$LA"
plutil -lint "$LA" >/dev/null
echo "YOGASTATUS_INSTALLED app=$APP profile=$PROFILE_DIR launchagent=$LA backup_suffix=.old-$DATE"
