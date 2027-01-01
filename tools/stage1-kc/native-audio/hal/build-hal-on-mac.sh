#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../../../.." && pwd)"
MAC_HOST="${MAC_HOST:-mac-builder}"
REMOTE_DIR="~/x1e-audio-hal"
OUT_DIR="$ROOT/build/stage5-audio"

mkdir -p "$OUT_DIR"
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

# Community opt-in (MEDION 14 S1 Elite): plug-in for the headphone jack of a kernel built with X1E_WCD9385=1.
if [ "${X1E_WCD9385:-0}" = "1" ]; then
  scp -q "$ROOT/tools/stage1-kc/native-audio/hal/X1EJackPlugIn.c" \
         "$ROOT/tools/stage1-kc/native-audio/hal/Jack-Info.plist" \
         "$MAC_HOST:$REMOTE_DIR/hal/"
  ssh -o BatchMode=yes "$MAC_HOST" "bash -euo pipefail -c '
cd $REMOTE_DIR
rm -rf X1EJack.driver
mkdir -p X1EJack.driver/Contents/MacOS
cp hal/Jack-Info.plist X1EJack.driver/Contents/Info.plist
clang -O2 -Wall -Wextra -Werror -bundle -arch arm64e -arch arm64 \
  -mmacosx-version-min=14.0 \
  -framework CoreAudio -framework CoreFoundation -framework IOKit \
  hal/X1EJackPlugIn.c -o X1EJack.driver/Contents/MacOS/X1EJack
codesign --force --sign - --timestamp=none X1EJack.driver
file X1EJack.driver/Contents/MacOS/X1EJack
'"
  rm -rf "$OUT_DIR/X1EJack.driver"
  scp -rq "$MAC_HOST:$REMOTE_DIR/X1EJack.driver" "$OUT_DIR/X1EJack.driver"
  echo "Built: $OUT_DIR/X1EJack.driver"
fi
