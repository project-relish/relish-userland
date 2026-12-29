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
scp -q $O out/macos/dpaux dock/relish-dockd.sh dock/com.relish.dockd.plist "$H:/tmp/"
ssh $O "$H" 'set -e; mkdir -p /var/local/bin /var/local/dp
install -m 0755 /tmp/dpaux /var/local/bin/dpaux
install -m 0755 /tmp/relish-dockd.sh /var/local/bin/relish-dockd.sh
install -m 0644 /tmp/com.relish.dockd.plist /Library/LaunchDaemons/com.relish.dockd.plist
launchctl bootout system/com.relish.dockd 2>/dev/null || true
launchctl enable system/com.relish.dockd
launchctl bootstrap system /Library/LaunchDaemons/com.relish.dockd.plist
sleep 2; launchctl print system/com.relish.dockd | grep -E "state =|pid =" ; tail -3 /var/local/dp/dockd.log'
