#!/bin/sh
# build-hal.sh: the speaker's driver for macOS's coreaudiod, out/macos/HakiosAudio.driver (called by ../build-macos.sh and scripts/macos/sound-fix.sh)
set -e
cd "$(dirname "$0")/.."
A=../ios/audio B=out/macos/HakiosAudio.driver
SDK=$(xcrun --sdk macosx --show-sdk-path)
rm -rf "$B"; mkdir -p "$B/Contents/MacOS"
# a Mac wants one channel of one microphone; the second file: relish122, the end of a sound
xcrun --sdk macosx clang -arch arm64e -mmacos-version-min=14.0 -isysroot "$SDK" -O1 -Wall -bundle -DCODEC_CHANNELS=1 \
	-framework CoreFoundation -lobjc -o "$B/Contents/MacOS/HakiosAudio" $A/audio_plugin.c macos/audio-stop-fix.c
sed 's#<string>iPhoneOS</string>#<string>MacOSX</string>#' $A/audio_plugin.plist > "$B/Contents/Info.plist"
plutil -lint "$B/Contents/Info.plist"
codesign -f -s - "$B"
echo "$B"
