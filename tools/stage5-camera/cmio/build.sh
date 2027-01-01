#!/usr/bin/env bash
# C5: compile, precompile Metal video effects library, and (on macOS) sign and strictly verify
# the CMIO camera extension and its installer app -> build/stage5-camera/X1E Camera Extension.app
set -euo pipefail

TMP_CLEANUP_DIRS=()
cleanup_tmp_dirs() {
  local rc=$?
  local d
  for d in "${TMP_CLEANUP_DIRS[@]+"${TMP_CLEANUP_DIRS[@]}"}"; do
    if [[ -n "$d" && -d "$d" ]]; then
      rm -rf "$d"
    fi
  done
  return "$rc"
}
trap cleanup_tmp_dirs EXIT

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
SRC="$ROOT/tools/stage5-camera/cmio"
HOST_OS="$(uname -s)"
if [[ -n "${MACOS_SDK:-}" ]]; then
  SDK="$MACOS_SDK"
elif [[ "$HOST_OS" == "Darwin" ]]; then
  SDK="$(xcrun --show-sdk-path)"
else
  SDK="$HOME/Documents/Github/xnulinux-dvm/toolchains/sdks/MacOSX26.1.sdk"
fi
OUT="${C5_OUT_DIR:-$ROOT/build/stage5-camera}"
APP="$OUT/X1E Camera Extension.app"
APP_ID=com.x1e.camera.sysext
EXT_ID=com.x1e.camera.sysext.Extension
EXT="$APP/Contents/Library/SystemExtensions/$EXT_ID.systemextension"
VERSION="${C5_VERSION:-3}"
# registerassistantservice: the Mach service name must start with one of the extension's App Groups (measured, 27.3)
APP_GROUP=com.x1e.camera
# launchd runs CMIO extensions under the system "cmioextension" sandbox profile whatever the entitlements say (measured);
# temporary-exception.sbpl is not honoured there (deny sysctl-write). Kept for the record; C5_SANDBOX=false changes nothing.
SANDBOX="${C5_SANDBOX:-true}"
SIGN_IDENTITY="${SIGN_IDENTITY:--}"
if [[ -z "${C5_SIGN:-}" ]]; then
  if [[ "$HOST_OS" == "Darwin" ]]; then C5_SIGN=1; else C5_SIGN=0; fi
fi

LD_FLAGS=()
if [[ "$HOST_OS" != "Darwin" ]]; then
  LD_FLAGS=(-fuse-ld=lld)
fi

mkdir -p "$OUT"
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$EXT/Contents/MacOS" "$EXT/Contents/Resources"

compile_metallib() {
  local src_metal="$1"
  local out_metallib="$2"

  if xcrun -sdk macosx -f metal >/dev/null 2>&1 && xcrun -sdk macosx -f metallib >/dev/null 2>&1; then
    local air="$OUT/X1EVideoEffects.air"
    xcrun -sdk macosx metal -c -std=macos-metal2.4 -mmacosx-version-min=15.0 -O2 "$src_metal" -o "$air"
    xcrun -sdk macosx metallib "$air" -o "$out_metallib"
    rm -f "$air"
    echo "precompiled default.metallib via xcrun metal+metallib"
    return 0
  fi

  if [[ "$HOST_OS" != "Darwin" ]]; then
    echo "ERROR: xcrun metal/metallib not available on non-Darwin host" >&2
    return 1
  fi

  # Fallback for CommandLineTools-only macOS hosts without Xcode MetalToolchain:
  # invoke Metal.framework offline compiler once at build time to emit standard MTLB AIR bitcode.
  local helper_src="$OUT/compile-metallib.mm"
  local helper_bin="$OUT/compile-metallib"
  cat > "$helper_src" <<'METALLIB_HELPER'
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#include <cstdio>

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 3) { fprintf(stderr, "usage: compile-metallib <in.metal> <out.metallib>\n"); return 2; }
        NSString *inPath = [NSString stringWithUTF8String:argv[1]];
        NSString *outPath = [NSString stringWithUTF8String:argv[2]];
        NSError *err = nil;
        NSString *src = [NSString stringWithContentsOfFile:inPath encoding:NSUTF8StringEncoding error:&err];
        if (!src) { fprintf(stderr, "read failed: %s\n", err ? err.localizedDescription.UTF8String : "unknown"); return 1; }
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { fprintf(stderr, "no Metal device available for offline metallib generation\n"); return 1; }
        MTLCompileOptions *opts = [MTLCompileOptions new];
        opts.languageVersion = MTLLanguageVersion2_4;
        id<MTLLibrary> lib = [dev newLibraryWithSource:src options:opts error:&err];
        if (!lib) { fprintf(stderr, "metal compile error: %s\n", err ? err.localizedDescription.UTF8String : "unknown"); return 1; }
        SEL serSel = sel_registerName("serializeToURL:error:");
        if (![lib respondsToSelector:serSel]) { fprintf(stderr, "MTLLibrary missing serializeToURL:error:\n"); return 1; }
        NSURL *outUrl = [NSURL fileURLWithPath:outPath];
        BOOL ok = ((BOOL(*)(id, SEL, id, id*))objc_msgSend)(lib, serSel, outUrl, &err);
        if (!ok) { fprintf(stderr, "serializeToURL failed: %s\n", err ? err.localizedDescription.UTF8String : "unknown"); return 1; }
        /* Round-trip verify the emitted MTLB file loads cleanly with zero runtime compilation. */
        id<MTLLibrary> verifyLib = [dev newLibraryWithURL:outUrl error:&err];
        if (!verifyLib || verifyLib.functionNames.count == 0) {
            fprintf(stderr, "metallib reload verify failed: %s\n", err ? err.localizedDescription.UTF8String : "empty");
            return 1;
        }
        printf("precompiled default.metallib via Metal.framework (%lu kernels)\n",
               (unsigned long)verifyLib.functionNames.count);
        return 0;
    }
}
METALLIB_HELPER
  /usr/bin/clang++ -std=c++17 -O2 -fobjc-arc -isysroot "$SDK" \
    -cxx-isystem "$SDK/usr/include/c++/v1" \
    -framework Foundation -framework Metal "$helper_src" -o "$helper_bin"
  "$helper_bin" "$src_metal" "$out_metallib"
  rm -f "$helper_src" "$helper_bin"
}

compile_metallib "$SRC/X1EVideoEffects.metal" "$EXT/Contents/Resources/default.metallib"

CC=(/usr/bin/clang -target arm64-apple-macos15.0 -isysroot "$SDK" "${LD_FLAGS[@]}" -O2 -Wall -Wextra -Werror -fobjc-arc)
"${CC[@]}" -framework Foundation -framework SystemExtensions -o "$APP/Contents/MacOS/X1ECameraInstaller" "$SRC/installer.m"
# Keep device and stream identities stable across local rebuilds.
ids="$OUT/camera-ids.h"
if [[ ! -s "$ids" ]]; then
  python3 - "$ids" <<'PYTHON'
import sys
import uuid
with open(sys.argv[1], 'x') as output:
    for name in ('DEVICE', 'STREAM'):
        print(f'#define X1E_CAMERA_{name} "{uuid.uuid4()}"', file=output)
PYTHON
fi

obj_dir="$(mktemp -d "${TMPDIR:-/tmp}/x1e-cmio-obj.XXXXXX")"
TMP_CLEANUP_DIRS+=("$obj_dir")
/usr/bin/clang -target arm64-apple-macos15.0 -isysroot "$SDK" -O2 -Wall -Wextra -Werror -fobjc-arc \
  -include "$ids" -Wno-unused-parameter -I"$ROOT/tools/stage5-camera" -I"$SRC" \
  -c "$SRC/X1ECameraExtension.m" -o "$obj_dir/X1ECameraExtension.o"
/usr/bin/clang -target arm64-apple-macos15.0 -isysroot "$SDK" -O2 -Wall -Wextra -Werror -fobjc-arc \
  -I"$ROOT/tools/stage5-camera" -I"$SRC" \
  -c "$SRC/X1EVideoEffectsState.m" -o "$obj_dir/X1EVideoEffectsState.o"
/usr/bin/clang++ -target arm64-apple-macos15.0 -isysroot "$SDK" \
  -cxx-isystem "$SDK/usr/include/c++/v1" -std=c++17 -O2 -Wall -Wextra -Werror -fobjc-arc \
  -I"$ROOT/tools/stage5-camera" -I"$SRC" \
  -c "$SRC/X1EVideoEffectsPipeline.mm" -o "$obj_dir/X1EVideoEffectsPipeline.o"
/usr/bin/clang++ -target arm64-apple-macos15.0 -isysroot "$SDK" "${LD_FLAGS[@]}" -fobjc-arc \
  "$obj_dir/X1ECameraExtension.o" \
  "$obj_dir/X1EVideoEffectsState.o" \
  "$obj_dir/X1EVideoEffectsPipeline.o" \
  -framework Foundation -framework CoreMediaIO -framework CoreMedia -framework CoreVideo \
  -framework Accelerate -framework Metal -framework Vision -framework CoreML \
  -o "$EXT/Contents/MacOS/$EXT_ID"
rm -rf "$obj_dir"

cat > "$APP/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleIdentifier</key><string>com.x1e.camera.sysext</string>
  <key>CFBundleName</key><string>X1E Camera Extension</string>
  <key>CFBundleExecutable</key><string>X1ECameraInstaller</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>0.$VERSION</string>
  <key>CFBundleVersion</key><string>$VERSION</string>
  <key>LSMinimumSystemVersion</key><string>15.0</string>
  <key>LSUIElement</key><true/>
</dict></plist>
EOF
cat > "$EXT/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>CFBundleIdentifier</key><string>$EXT_ID</string>
  <key>CFBundleName</key><string>X1E Camera</string>
  <key>CFBundleDisplayName</key><string>X1E Camera</string>
  <key>CFBundleExecutable</key><string>$EXT_ID</string>
  <key>CFBundlePackageType</key><string>SYSX</string>
  <key>CFBundleShortVersionString</key><string>0.$VERSION</string>
  <key>CFBundleVersion</key><string>$VERSION</string>
  <key>LSMinimumSystemVersion</key><string>15.0</string>
  <key>NSSystemExtensionUsageDescription</key><string>X1E front camera (OV02C10)</string>
  <key>CMIOExtension</key><dict>
    <key>CMIOExtensionMachServiceName</key><string>$APP_GROUP.service</string>
  </dict>
</dict></plist>
EOF
cat > "$OUT/c5-host.entitlements" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>com.apple.developer.system-extension.install</key><true/>
</dict></plist>
EOF
# The CMIO extension runs sandboxed; the kext interface is sysctl, which the app sandbox does not open by itself.
# The SBPL exception (honoured because AMFI is off on this machine) allows the two sysctls and the Mach service name.
cat > "$OUT/c5-ext.entitlements" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
  <key>com.apple.security.app-sandbox</key><$SANDBOX/>
  <key>com.apple.security.application-groups</key><array><string>$APP_GROUP</string></array>
  <key>com.apple.security.temporary-exception.sbpl</key><array>
    <string>(allow sysctl-read sysctl-write (sysctl-name-prefix "debug.x1e_camera"))</string>
    <string>(allow mach-register (global-name "$APP_GROUP.service"))</string>
  </array>
</dict></plist>
EOF
verify_bundle() {
  plutil -lint "$APP/Contents/Info.plist" >/dev/null
  plutil -lint "$EXT/Contents/Info.plist" >/dev/null
  [[ -s "$EXT/Contents/Resources/default.metallib" ]] || { echo "ERROR: missing default.metallib in extension bundle" >&2; exit 1; }

  codesign --verify --deep --strict --verbose=2 "$EXT"
  codesign --verify --deep --strict --verbose=2 "$APP"

  local ext_info app_info ext_id_got app_id_got ext_team app_team ext_ent app_ent mach_svc
  ext_info="$(codesign -dvv "$EXT" 2>&1)"
  app_info="$(codesign -dvv "$APP" 2>&1)"

  ext_id_got="$(printf '%s\n' "$ext_info" | sed -n 's/^Identifier=//p' | head -n 1)"
  app_id_got="$(printf '%s\n' "$app_info" | sed -n 's/^Identifier=//p' | head -n 1)"
  ext_team="$(printf '%s\n' "$ext_info" | sed -n 's/^TeamIdentifier=//p' | head -n 1)"
  app_team="$(printf '%s\n' "$app_info" | sed -n 's/^TeamIdentifier=//p' | head -n 1)"

  [[ "$ext_id_got" == "$EXT_ID" ]] || { echo "ERROR: ext Identifier mismatch: $ext_id_got != $EXT_ID" >&2; exit 1; }
  [[ "$app_id_got" == "$APP_ID" ]] || { echo "ERROR: app Identifier mismatch: $app_id_got != $APP_ID" >&2; exit 1; }
  [[ "$ext_team" == "$app_team" ]] || { echo "ERROR: TeamIdentifier mismatch: ext=$ext_team app=$app_team" >&2; exit 1; }

  ext_ent="$(codesign -d --entitlements :- "$EXT" 2>/dev/null)"
  app_ent="$(codesign -d --entitlements :- "$APP" 2>/dev/null)"
  printf '%s\n' "$ext_ent" | grep -Fq "com.apple.security.application-groups" || { echo "ERROR: missing app-groups entitlement" >&2; exit 1; }
  printf '%s\n' "$ext_ent" | grep -Fq "$APP_GROUP" || { echo "ERROR: missing $APP_GROUP in app-groups" >&2; exit 1; }
  printf '%s\n' "$app_ent" | grep -Fq "com.apple.developer.system-extension.install" || { echo "ERROR: missing system-extension.install entitlement" >&2; exit 1; }

  mach_svc="$(plutil -extract CMIOExtension.CMIOExtensionMachServiceName raw "$EXT/Contents/Info.plist")"
  [[ "$mach_svc" == "$APP_GROUP."* ]] || { echo "ERROR: MachServiceName ($mach_svc) does not start with $APP_GROUP." >&2; exit 1; }

  echo "verified bundle: app=$app_id_got ext=$ext_id_got team='$app_team' mach=$mach_svc"
}

if [[ "$C5_SIGN" == "1" ]]; then
  EXTRA_CS_FLAGS=()
  if [[ "$SIGN_IDENTITY" == "-" ]]; then
    EXTRA_CS_FLAGS+=(--timestamp=none)
  fi
  if [[ -n "${SIGN_KEYCHAIN:-}" ]]; then
    EXTRA_CS_FLAGS+=(--keychain "$SIGN_KEYCHAIN")
  fi

  # Sign inside-out (never --deep, which would clobber distinct extension vs host entitlements).
  codesign --force --sign "$SIGN_IDENTITY" "${EXTRA_CS_FLAGS[@]}" \
    --identifier "$EXT_ID" --entitlements "$OUT/c5-ext.entitlements" "$EXT"
  codesign --force --sign "$SIGN_IDENTITY" "${EXTRA_CS_FLAGS[@]}" \
    --identifier "$APP_ID" --entitlements "$OUT/c5-host.entitlements" "$APP"

  verify_bundle
fi

file "$APP/Contents/MacOS/X1ECameraInstaller" "$EXT/Contents/MacOS/$EXT_ID"
echo "built $APP (version 0.$VERSION/$VERSION, sign=${C5_SIGN}:${SIGN_IDENTITY})"
