#!/bin/bash
# 2026-12-08: install the macOS speaker stack (userland/build-macos.sh outputs) into a root.
#   live, over SSH (files already copied to /var/local/audio-new/):   bash audio-install.sh /
#   into a mounted root image (sudo):                                 bash audio-install.sh /path/to/root
# Expects in $SRC (default /var/local/audio-new): adspd tfa HakiosAudio.driver/ adspd.boot fw/adsp.* tfa98xx.cnt
set -eu
R=${1:?root}; SRC=${SRC:-$R/private/var/local/audio-new}
L="$R/private/var/local"
install -d -m 0755 "$L/bin" "$L/fw/adsp"
install -m 0755 "$SRC/adspd" "$SRC/tfa" "$L/bin/"
install -m 0644 "$SRC"/fw/adsp.* "$L/fw/adsp/"
for j in adspr.jsn adspua.jsn; do [ -f "$SRC/fw/$j" ] && install -m 0644 "$SRC/fw/$j" "$L/fw/adsp/"; done
install -m 0644 "$SRC/tfa98xx.cnt" "$L/fw/tfa98xx.cnt"
install -m 0644 "$SRC/adspd.boot" "$L/adspd.boot"
P="$R/Library/Audio/Plug-Ins/HAL/HakiosAudio.driver"
rm -rf "$P"; mkdir -p "$(dirname "$P")"; cp -R "$SRC/HakiosAudio.driver" "$P"; chown -R 0:0 "$P"
J="$R/System/Library/LaunchDaemons/com.sweet.adspd.plist"
cat > "$J" <<'PL'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
	<key>Label</key><string>com.sweet.adspd</string>
	<key>ProgramArguments</key><array><string>/var/local/bin/adspd</string><string>serve</string></array>
	<key>RunAtLoad</key><true/><key>KeepAlive</key><true/>
	<key>EnvironmentVariables</key><dict><key>ADSPD_BOOT</key><string>30</string><key>PMEM_DIRECT</key><string>1</string></dict>
	<key>POSIXSpawnType</key><string>Interactive</string>
	<key>StandardOutPath</key><string>/var/local/adspd.out</string><key>StandardErrorPath</key><string>/var/local/adspd.out</string>
</dict></plist>
PL
chown 0:0 "$J"; chmod 0644 "$J"
echo "audio stack installed in $R"
if [ "$R" = / ]; then
	launchctl bootstrap system "$J" 2>/dev/null || launchctl kickstart -k system/com.sweet.adspd
	sleep 2; killall coreaudiod 2>/dev/null || true
	echo "adspd started, coreaudiod restarted"
fi
