#!/bin/sh
# install-dockd.sh (run on the Mac): build dpaux, copy it and relish-dockd to the phone, start the daemon.
#   sh install-dockd.sh [ssh-host] [PHONE_IP]        (default guacmac)
# Re-runnable: it replaces what is there and restarts the daemon. Needs the phone booted into macOS, on Wi-Fi.
set -e
H=${1:-guacmac}
O=${2:+-o HostName=$2}
cd "$(dirname "$0")/.."
SDK=$(xcrun --sdk macosx --show-sdk-path)
mkdir -p out/macos
xcrun --sdk macosx clang -arch arm64 -mmacos-version-min=14.0 -isysroot "$SDK" -O2 -Wno-unused-parameter \
	-o out/macos/dpaux usb/dpaux.c wland/pmem.c -Iwland -Iusb
codesign -f -s - out/macos/dpaux
xcrun --sdk macosx clang -arch arm64 -mmacos-version-min=14.0 -isysroot "$SDK" -O2 -Wall -framework CoreGraphics \
	-o out/macos/relish-screens dock/relish-screens.c
codesign -f -s - out/macos/relish-screens
xcrun --sdk macosx clang -arch arm64 -mmacos-version-min=14.0 -isysroot "$SDK" -O2 -fobjc-arc -framework Foundation \
	-framework CoreGraphics -o out/macos/sweet-displayd jb/sweet-displayd.m		# relish123: the phone's screen stays on beside a monitor
codesign -f -s - --entitlements macos/sweet-displayd-ents.plist out/macos/sweet-displayd
scp -q $O out/macos/sweet-displayd out/macos/dpaux out/macos/relish-screens dock/relish-dockd.sh dock/com.relish.dockd.plist "$H:/tmp/"
ssh $O "$H" 'set -e; mkdir -p /var/local/bin /var/local/dp
install -m 0755 /tmp/dpaux /var/local/bin/dpaux
install -m 0755 /tmp/relish-screens /var/local/bin/relish-screens
install -m 0755 /tmp/sweet-displayd /var/local/bin/sweet-displayd
launchctl kickstart -k system/com.sweet.displayd
install -m 0755 /tmp/relish-dockd.sh /var/local/bin/relish-dockd.sh
install -m 0644 /tmp/com.relish.dockd.plist /Library/LaunchDaemons/com.relish.dockd.plist
launchctl bootout system/com.relish.dockd 2>/dev/null || true
launchctl enable system/com.relish.dockd
launchctl bootstrap system /Library/LaunchDaemons/com.relish.dockd.plist
sleep 2; launchctl print system/com.relish.dockd | grep -E "state =|pid =" ; tail -3 /var/local/dp/dockd.log'
