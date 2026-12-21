#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Build x1e-lowpowerd on an arm64 Mac: mirrors macOS Low Power Mode into debug.x1e_lowpower.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT="${1:-$ROOT/build/macos/x1e-lowpowerd}"
mkdir -p "$(dirname "$OUT")"
clang -O2 -fobjc-arc -framework Foundation "$ROOT/tools/macos/x1e-lowpowerd.m" -o "$OUT"
codesign --force --sign - "$OUT" >/dev/null 2>&1 || true
echo "built $OUT"
