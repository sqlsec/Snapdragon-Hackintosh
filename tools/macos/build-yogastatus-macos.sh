#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build and ad-hoc sign YogaStatus.app on a macOS host.
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT=${1:-"$ROOT/build/yogastatus"}
python3 "$ROOT/tools/macos/yogastatus/build.py" "$OUT"
sha256sum "$OUT/install/Applications/YogaStatus.app/Contents/MacOS/YogaStatus" 2>/dev/null || \
  shasum -a 256 "$OUT/install/Applications/YogaStatus.app/Contents/MacOS/YogaStatus"
