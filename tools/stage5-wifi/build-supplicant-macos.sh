#!/usr/bin/env bash
# 阶段 5 W5：在 Linux 宿主机上交叉编译 wpa_supplicant 2.12 + UniXNU driver_sheng（macOS arm64），
# 并生成 launchd 作业与安装脚本，供 make-wifi-addon.py 打进 addon（内核经 sysctl 只读提供给靶机）。
#
# 输入：build/ath12k/src（refs/UniXNU_Ath12kWifi 的副本，fetch-sources + prepare 已跑过；含锁定的 supplicant 源码包）。
# 输出：build/stage5-wifi/bundle/{x1e-wpa_supplicant, org.x1e.wifi.supplicant.plist, x1e-wifi-install.sh}
#
# 许可：wpa_supplicant 是 BSD 许可；driver_sheng / nw_control_client 等适配代码来自 UniXNU Ath12kWifi，按其原许可作为独立组件使用，
# 不进本仓库源码。产物只在 build/ 和实验 ESP 上，不进 git。
#
# 不用 xcrun：直接 clang -target arm64-apple-macos15.0 + xnulinux-dvm 的 MacOSX26.1.sdk + ld64.lld（arm64 产物由 lld 自动 ad-hoc 签名，
# 安装脚本在靶机上再 codesign -s - 一次）。不做 arm64e（lld 不支持 arm64e 认证重定位，见阶段 4.9 记录）。
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
SRC="$ROOT/build/ath12k/src"
SDK="${MACOS_SDK:-$HOME/Documents/Github/xnulinux-dvm/toolchains/sdks/MacOSX26.1.sdk}"
OBJ="$SRC/out/wpa-macos"
OUT="$ROOT/build/stage5-wifi/bundle"
if [ "${X1E_WIFI_BUNDLE_REUSE:-0}" = "1" ]; then
  for f in x1e-wpa_supplicant org.x1e.wifi.supplicant.plist x1e-wifi-install.sh; do
    [ -s "$OUT/$f" ] || { echo "ERROR: X1E_WIFI_BUNDLE_REUSE=1 requires prebuilt $OUT/$f" >&2; exit 1; }
  done
  echo "reusing prebuilt supplicant bundle in $OUT"
  sha256sum "$OUT/x1e-wpa_supplicant" "$OUT/org.x1e.wifi.supplicant.plist" "$OUT/x1e-wifi-install.sh"
  exit 0
fi
mkdir -p "$OBJ" "$OUT"

python3 "$SRC/tools/prepare-supplicant.py" >/dev/null
TARGET=(-target arm64-apple-macos15.0 -isysroot "$SDK")
CFLAGS="${TARGET[*]} -O2 -g -Wall -MMD -Werror=implicit-function-declaration -I$SRC/include -I$SRC/userspace -I$SRC/out/wpa-src/wpa_supplicant"
LDFLAGS="${TARGET[*]} -fuse-ld=lld"
rm -f "$SRC/out/wpa-src/wpa_supplicant/wpa_supplicant"
if ! make -C "$SRC/out/wpa-src/wpa_supplicant" -j"$(nproc)" wpa_supplicant V=1 CC=clang BUILDDIR="$OBJ" \
     "EXTRA_CFLAGS=$CFLAGS" "LDFLAGS=$LDFLAGS" > "$OBJ/build.log" 2>&1; then
  grep -E "error|Error" "$OBJ/build.log" | head -30
  exit 1
fi
install -m 0755 "$SRC/out/wpa-src/wpa_supplicant/wpa_supplicant" "$OUT/x1e-wpa_supplicant"
# 不 strip：保留 lld 的 ad-hoc 签名（即使靶机上的 codesign 重签失败也能运行）。
file "$OUT/x1e-wpa_supplicant" | grep -q "Mach-O 64-bit arm64 executable"

cat > "$OUT/org.x1e.wifi.supplicant.plist" <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>Label</key>
	<string>org.x1e.wifi.supplicant</string>
	<key>ProgramArguments</key>
	<array>
		<string>/usr/local/libexec/x1e-wpa_supplicant</string>
		<string>-Dsheng</string>
		<string>-ien0</string>
		<string>-c/usr/local/etc/x1e-wifi/wpa_supplicant.conf</string>
		<string>-s</string>
	</array>
	<key>RunAtLoad</key>
	<true/>
	<key>KeepAlive</key>
	<true/>
	<key>ThrottleInterval</key>
	<integer>5</integer>
	<key>UserName</key>
	<string>root</string>
	<key>Umask</key>
	<integer>63</integer>
	<key>ProcessType</key>
	<string>Interactive</string>
</dict>
</plist>
PLIST

SUP_SHA=$(sha256sum "$OUT/x1e-wpa_supplicant" | cut -d' ' -f1)
PLIST_SHA=$(sha256sum "$OUT/org.x1e.wifi.supplicant.plist" | cut -d' ' -f1)
cat > "$OUT/x1e-wifi-install.sh" <<EOF
#!/bin/sh
# X1E W5 Wi-Fi supplicant installer. Get and run it on the target (Terminal, macOS on the Yoga):
#   sysctl -b debug.x1e_wifi_install > /tmp/x1e-wifi-install.sh && sudo sh /tmp/x1e-wifi-install.sh
# Installs /usr/local/libexec/x1e-wpa_supplicant + /Library/LaunchDaemons/org.x1e.wifi.supplicant.plist from the
# kernel's addon (sysctl debug.x1e_wifi_supplicant / debug.x1e_wifi_plist), checks SHA-256, starts the job.
# Undo: sudo launchctl bootout system/org.x1e.wifi.supplicant; sudo rm /Library/LaunchDaemons/org.x1e.wifi.supplicant.plist
set -e
[ "\$(id -u)" = 0 ] || { echo "run with sudo"; exit 1; }
BIN=/usr/local/libexec/x1e-wpa_supplicant
PLIST=/Library/LaunchDaemons/org.x1e.wifi.supplicant.plist
LABEL=org.x1e.wifi.supplicant
BIN_OLD="\$BIN.prev-install"
PLIST_OLD="\$PLIST.prev-install"
mkdir -p /usr/local/libexec /usr/local/etc/x1e-wifi
sysctl -b debug.x1e_wifi_supplicant > "\$BIN.new"
echo "$SUP_SHA  \$BIN.new" | shasum -a 256 -c -
sysctl -b debug.x1e_wifi_plist > "\$PLIST.new"
echo "$PLIST_SHA  \$PLIST.new" | shasum -a 256 -c -
chown root:wheel "\$BIN.new" "\$PLIST.new"
chmod 755 "\$BIN.new"
chmod 644 "\$PLIST.new"
plutil -lint "\$PLIST.new" >/dev/null
codesign --force --sign - --identifier org.x1e.wifi.supplicant "\$BIN.new" || echo "codesign failed; keeping the linker ad-hoc signature"
printf '# Networks arrive from the kernel control channel (join.txt in the addon).\nap_scan=1\n' > /usr/local/etc/x1e-wifi/wpa_supplicant.conf
chmod 600 /usr/local/etc/x1e-wifi/wpa_supplicant.conf
[ ! -f "\$BIN" ] || cp -p "\$BIN" "\$BIN_OLD"
[ ! -f "\$PLIST" ] || cp -p "\$PLIST" "\$PLIST_OLD"
service_loaded() { launchctl print "system/\$LABEL" >/dev/null 2>&1; }
stop_service() {
  launchctl bootout "system/\$LABEL" 2>/dev/null || true
  i=0
  while service_loaded && [ "\$i" -lt 30 ]; do
    sleep 1
    i=\$((i + 1))
  done
}
start_service() {
  if service_loaded; then
    launchctl enable "system/\$LABEL" 2>/dev/null || true
    launchctl kickstart -k "system/\$LABEL" 2>/dev/null || true
    return 0
  fi
  launchctl enable "system/\$LABEL" 2>/dev/null || true
  i=0
  while [ "\$i" -lt 5 ]; do
    i=\$((i + 1))
    if launchctl bootstrap system "\$PLIST"; then
      return 0
    fi
    sleep 2
  done
  return 1
}
stop_service
mv -f "\$BIN.new" "\$BIN"
mv -f "\$PLIST.new" "\$PLIST"
if ! start_service; then
  echo "ERROR: launchd could not start \$LABEL; restoring previous files" >&2
  if [ -f "\$BIN_OLD" ]; then cp -p "\$BIN_OLD" "\$BIN"; fi
  if [ -f "\$PLIST_OLD" ]; then cp -p "\$PLIST_OLD" "\$PLIST"; fi
  stop_service
  start_service || true
  exit 1
fi
rm -f "\$BIN_OLD" "\$PLIST_OLD"
sleep 3
launchctl print "system/\$LABEL" | grep -E "state|pid|runs|last exit" || true
echo "installed; en0 should get an address within ~30 s:"
sleep 20
ipconfig getifaddr en0 || { echo "no address yet; asking for DHCP"; ipconfig set en0 DHCP; sleep 10; ipconfig getifaddr en0 || true; }
EOF
chmod 755 "$OUT/x1e-wifi-install.sh"
ls -l "$OUT"
echo "supplicant sha256 $SUP_SHA"
