#!/bin/sh
# Build the userland helpers the macOS 27 root needs, for macOS (arm64, ad-hoc signed): macOS does not run iOS-platform
# binaries. Plain C, no frameworks, same sources as the iOS build (userland/build.sh).
# ONLY=helpers: stop after Wi-Fi, brightness, Bluetooth and sound (scripts/macos/macos27-helpers-install.sh).
#
#   userland/build-macos.sh      -> userland/out/macos/wland
set -e
cd "$(dirname "$0")"
SDK=$(xcrun --sdk macosx --show-sdk-path)
CC="xcrun --sdk macosx clang -arch arm64 -mmacos-version-min=14.0 -isysroot $SDK -O2 -Wall -Wextra"
mkdir -p out/macos
# Wi-Fi (userland/wland/README.md). Its netsvc step (configd) is iOS-only and just logs a failure on macOS: the
# address, route and SSH work without it; DNS for the phone itself waits for a macOS netsvc.
# 2026-12-28: Wi-Fi, Bluetooth and sound are built from iOS's sources (../ios); the copies in macos/wland, bt, adsp and audio are old, only the
# USB and dock programs below still use their pmem.c.
I=../ios
(cd $I/wland && $CC -DWLAND_MACOS -Wno-unused-parameter -o ../../macos/out/macos/wland wland.c smem.c pmem.c glink.c link.c qmi.c rmtfs.c \
	pdmapper.c tftp.c scm.c wlfw.c radio.c ipnet.c bridge.c dms.c gnss.c mdm.c gps5g.c -framework IOKit -framework CoreFoundation)
codesign -f -s - out/macos/wland
echo out/macos/wland
# Brightness (the panel's own, DCS 0x51) and Night Shift (the display controller's colour stage) for macOS:
# userland/jb/sweet-displayd.m with DisplayServices as the brightness source (2026-11-22).
xcrun --sdk macosx clang -arch arm64 -mmacos-version-min=14.0 -isysroot $SDK -O2 -fobjc-arc -framework Foundation \
	-framework CoreGraphics -o out/macos/sweet-displayd jb/sweet-displayd.m
codesign -f -s - --entitlements macos/sweet-displayd-ents.plist out/macos/sweet-displayd
echo out/macos/sweet-displayd
# Bluetooth: btbridge (userland/bt) in its -p mode, a pty at /dev/cu.BLTH for macOS's bluetoothd (H4 transport,
# BT_HCI_TRANSPORT=H4) instead of iOS's kernel control (2026-11-22).
$CC -Wno-unused-parameter -Wno-sign-compare -o out/macos/btbridge $I/bt/btbridge.c $I/wland/pmem.c -I$I/wland -I$I/bt
codesign -f -s - out/macos/btbridge
echo out/macos/btbridge
# 2026-12-08 (hotdogg): speaker audio as on iOS: adspd boots the ADSP and runs the ASM playback stream from
# /var/local/pcm.ring, tfa brings the TFA9874 amps out of powerdown, HakiosAudio.driver (an AudioServerPlugIn,
# the same source as iOS) is the output device coreaudiod plays to. coreaudiod and its driver helper are arm64e,
# so the plug-in is arm64e; macOS wants the bundle layout Contents/{Info.plist,MacOS/}.
$CC -Wno-unused-parameter -o out/macos/adspd $I/adsp/adspd.c $I/adsp/edge.c $I/wland/smem.c $I/wland/qmi.c $I/wland/pmem.c -I$I/wland
codesign -f -s - out/macos/adspd
echo out/macos/adspd
$CC -Wno-unused-parameter -o out/macos/tfa $I/adsp/tfa.c $I/wland/pmem.c -I$I/wland
codesign -f -s - out/macos/tfa
echo out/macos/tfa
B=out/macos/HakiosAudio.driver
rm -rf "$B"; mkdir -p "$B/Contents/MacOS"
xcrun --sdk macosx clang -arch arm64e -mmacos-version-min=14.0 -isysroot $SDK -O1 -Wall -bundle \
	-framework CoreFoundation -o "$B/Contents/MacOS/HakiosAudio" -DCODEC_CHANNELS=1 $I/audio/audio_plugin.c	# a Mac wants one channel of one microphone
sed 's#<string>iPhoneOS</string>#<string>MacOSX</string>#' $I/audio/audio_plugin.plist > "$B/Contents/Info.plist"
plutil -lint "$B/Contents/Info.plist"
codesign -f -s - "$B"
echo "$B"
[ "${ONLY:-}" != helpers ] || exit 0
# 2026-12-08 (hotdogg): USB-C / host bring-up probe (read-only), userland/usb/usbprobe.c
$CC -Wno-unused-parameter -o out/macos/usbprobe usb/usbprobe.c wland/pmem.c -Iwland
codesign -f -s - out/macos/usbprobe
echo out/macos/usbprobe
$CC -Wno-unused-parameter -o out/macos/usbhost usb/usbhost.c wland/pmem.c -Iwland
codesign -f -s - out/macos/usbhost
echo out/macos/usbhost
# USB keyboards and mice (boot protocol, IOUSBHost.framework -> kern.sweet_usbhid -> SweetHID), 2026-12-09
xcrun --sdk macosx clang -arch arm64 -mmacos-version-min=14.0 -isysroot $SDK -O2 -fobjc-arc -framework Foundation \
	-framework IOKit -framework IOUSBHost -o out/macos/sweet-usbhidd usb/sweet-usbhidd.m
codesign -f -s - out/macos/sweet-usbhidd
echo out/macos/sweet-usbhidd
# 2026-12-11: rebootbl (jb/rebootbl.c): PMIC restart reason "bootloader", then reboot -> fastboot
$CC -o out/macos/rebootbl jb/rebootbl.c
codesign -f -s - out/macos/rebootbl
echo out/macos/rebootbl
# 2026-12-11: dpaux (usb/dpaux.c: DP alt mode, dock/undock, EDID modes) for relish-dockd (dock/)
$CC -Wno-unused-parameter -Wno-sign-compare -o out/macos/dpaux usb/dpaux.c wland/pmem.c -Iwland -Iusb
codesign -f -s - out/macos/dpaux
echo out/macos/dpaux
