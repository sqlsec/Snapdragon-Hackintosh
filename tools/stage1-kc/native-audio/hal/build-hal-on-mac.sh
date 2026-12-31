#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../../.." && pwd)"
OUT_DIR="${OUT_DIR:-$ROOT/build/stage5-audio}"

mkdir -p "$OUT_DIR"

if [[ "$(uname -s)" == "Darwin" && -z "${MAC_HOST:-}" ]]; then
    DRIVER="$OUT_DIR/X1EAudio.driver"
    rm -rf "$DRIVER"
    mkdir -p "$DRIVER/Contents/MacOS"
    cp "$ROOT/tools/stage1-kc/native-audio/hal/Info.plist" "$DRIVER/Contents/Info.plist"
    # Build universal arm64 + arm64e slice so arm64e coreaudiod loads cleanly
    clang -O2 -Wall -Wextra -Werror -bundle -arch arm64e -arch arm64 \
      -mmacosx-version-min=14.0 \
      -framework CoreAudio -framework CoreFoundation -framework IOKit \
      "$ROOT/tools/stage1-kc/native-audio/hal/X1EAudioPlugIn.c" \
      -o "$DRIVER/Contents/MacOS/X1EAudio"
    codesign --force --sign - --timestamp=none "$DRIVER"
    file "$DRIVER/Contents/MacOS/X1EAudio"
    codesign -dvvv "$DRIVER" 2>&1 | head -n 6
    echo "Built: $DRIVER"
    exit 0
fi

MAC_HOST="${MAC_HOST:-mac-builder}"
REMOTE_DIR="~/x1e-audio-hal"
ssh -o BatchMode=yes "$MAC_HOST" "mkdir -p $REMOTE_DIR/hal"
scp -q "$ROOT/tools/stage1-kc/native-audio/X1EAudioAbi.h" "$MAC_HOST:$REMOTE_DIR/"
scp -q "$ROOT/tools/stage1-kc/native-audio/hal/X1EAudioPlugIn.c" \
       "$ROOT/tools/stage1-kc/native-audio/hal/Info.plist" \
       "$MAC_HOST:$REMOTE_DIR/hal/"

ssh -o BatchMode=yes "$MAC_HOST" "bash -euo pipefail -c '
cd $REMOTE_DIR
rm -rf X1EAudio.driver
mkdir -p X1EAudio.driver/Contents/MacOS
cp hal/Info.plist X1EAudio.driver/Contents/Info.plist
# Build universal arm64 + arm64e slice so arm64e coreaudiod loads cleanly
clang -O2 -Wall -Wextra -Werror -bundle -arch arm64e -arch arm64 \
  -mmacosx-version-min=14.0 \
  -framework CoreAudio -framework CoreFoundation -framework IOKit \
  hal/X1EAudioPlugIn.c -o X1EAudio.driver/Contents/MacOS/X1EAudio
codesign --force --sign - --timestamp=none X1EAudio.driver
file X1EAudio.driver/Contents/MacOS/X1EAudio
codesign -dvvv X1EAudio.driver 2>&1 | head -n 6
'"

rm -rf "$OUT_DIR/X1EAudio.driver"
scp -rq "$MAC_HOST:$REMOTE_DIR/X1EAudio.driver" "$OUT_DIR/X1EAudio.driver"
echo "Built: $OUT_DIR/X1EAudio.driver"
