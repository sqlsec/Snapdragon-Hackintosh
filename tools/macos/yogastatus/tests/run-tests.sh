#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run YogaStatus host tests (build/sign, format, version, localization, popover layout).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../../.." && pwd)"
cd "$ROOT"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/yogastatus-tests.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

echo "== build/sign =="
bash tools/macos/build-yogastatus-macos.sh "$TMP/yogastatus"

echo "== format =="
clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
  -Itools/macos/yogastatus tools/macos/yogastatus/tests/format_test.c -lm -o "$TMP/format_test"
"$TMP/format_test"

echo "== version =="
clang -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
  -Itools/macos/yogastatus tools/macos/yogastatus/tests/version_test.c -o "$TMP/version_test"
"$TMP/version_test"

echo "== localization =="
python3 tools/macos/yogastatus/tests/localization_test.py

echo "== popover =="
mkdir -p "$TMP/yogastatus-popover"
xcrun clang -isysroot "$(xcrun --show-sdk-path)" -Wall -Wextra -Werror -fobjc-arc \
  -mmacosx-version-min=14.0 -Itools/macos/yogastatus \
  tools/macos/yogastatus/tests/popover_test.m \
  tools/macos/yogastatus/StatusPopoverView.m tools/macos/yogastatus/Controls.m \
  tools/macos/yogastatus/Prefs.m tools/macos/yogastatus/Profile.m \
  tools/macos/yogastatus/Registry.m tools/macos/yogastatus/SystemMetrics.m \
  -framework AppKit -framework Foundation -framework CoreGraphics -framework QuartzCore \
  -framework IOKit -framework ApplicationServices -framework SystemConfiguration \
  -o "$TMP/yogastatus-popover/popover_test"
cp -R tools/macos/yogastatus/en.lproj tools/macos/yogastatus/zh-Hans.lproj "$TMP/yogastatus-popover/"
"$TMP/yogastatus-popover/popover_test" -AppleLanguages '(en)' -ProfilePath boards/yoga-83ed.status-profile.json5
"$TMP/yogastatus-popover/popover_test" -AppleLanguages '(zh-Hans)' -ProfilePath boards/yoga-83ed.status-profile.json5
echo "YogaStatus host tests: PASS"
