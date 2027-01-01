#!/bin/sh
# Build the ios-sweet userland helpers for the iOS 16 root (arm64, A11: no
# arm64e), ad-hoc signed: the kernel makes signed binaries on the root
# volume platform binaries (patch 0035), so no other signature is needed.
#
#   userland/build.sh            -> userland/out/ (autorun, GPU tests, backboardd wrapper)
set -e
cd "$(dirname "$0")"
SDK=$(xcrun --sdk iphoneos --show-sdk-path)
CC="xcrun --sdk iphoneos clang -arch arm64 -mios-version-min=16.0 -isysroot $SDK -O2 -Wall -Wextra"
mkdir -p out
build() { # OUT SRC... [-- extra flags]
	out=$1; shift
	$CC -o "out/$out" "$@"
	codesign -f -s - "out/$out"
	echo "out/$out"
}
build sweet-autorun autorun/sweet-autorun.c
build redwood-gpu-test gputest/redwood-gpu-test.c -framework IOKit -framework CoreFoundation
build sweet-bbd bbd/sweet-bbd.c
build libsweet-bbd.dylib bbd/bbd-insert.c -dynamiclib -install_name /usr/lib/libsweet-bbd.dylib -framework IOSurface -Wl,-not_for_dyld_shared_cache \
	-framework IOKit -framework CoreFoundation
build libsweet-insert-test.dylib dyldtest/insert-test.c -dynamiclib -install_name /private/var/tmp/libsweet-insert-test.dylib
# removable system apps: runs SystemAppMigrator; signed again with the entitlements it needs
build sweet-sysapps sysapps/sweet-sysapps.m -fobjc-arc -framework Foundation
codesign -f -s - --entitlements sysapps/entitlements.plist out/sweet-sysapps
build sweet-fs fsutil/sweet-fs.c -framework CoreFoundation
# MobileGestalt answer cache editor (metal/gamekit for AB2; ArtworkDeviceSubType for the Dynamic Island); install to /usr/local/bin
build mgtool jb/mgtool.c -framework CoreFoundation
build perfstate jb/perfstate.c -framework CoreFoundation
codesign -f -s - --entitlements jb/perfstate-ents.plist out/perfstate
# reboot to fastboot (PMIC restart reason; needs boot-arg sweetpmem=1): install to /var/local/bin
build rebootbl jb/rebootbl.c
build kmsg kmsg/kmsg.c            # 2026-11-30: dmesg for the iOS root (kmsg -f "SWEET FB: 5s:" = frame rate)
build urlprops jb/urlprops.m -fobjc-arc -framework Foundation
build haptic jb/haptic.c
build auprobe jb/auprobe.c -framework CoreFoundation
build sweet-msd jb/sweet-msd.c
build runas jb/runas.c
build sweet-locd jb/sweet-locd.c
build sweet-cc jb/sweet-cc.c
build libsweet-ccvirt.dylib jb/ccvirt.c -dynamiclib -install_name /usr/lib/libsweet-ccvirt.dylib -Wl,-not_for_dyld_shared_cache
build libsweet-atcsfix.dylib jb/atcsfix.c -dynamiclib -install_name /usr/lib/libsweet-atcsfix.dylib -Wl,-not_for_dyld_shared_cache
build libsweet-autrace.dylib jb/autrace.c -dynamiclib -install_name /usr/lib/libsweet-autrace.dylib -Wl,-not_for_dyld_shared_cache -Wl,-U,_AudioObjectGetPropertyData,-U,_AudioObjectGetPropertyDataSize,-U,_AudioObjectSetPropertyData,-U,_AudioObjectHasProperty
build vibtest jb/vibtest.c -framework AudioToolbox -framework IOKit -framework CoreFoundation
build mgq jb/mgq.c -lMobileGestalt -framework CoreFoundation
# read-only look at the display controller the bootloader left running (brightness / Night Shift via DSPP PCC)
build dispprobe jb/dispprobe.c
# brightness / Night Shift by hand through DSPP0/1 PCC (CTL0 only; refuses if the controller is not as probed)
build dispcolor jb/dispcolor.c
# the panel's own brightness (DCS 0x51 over DSI0 during the bootloader's video mode); `panelbright probe` first
build panelbright jb/panelbright.c
# read-only: the panel's real frame timing (PINGPONG tear check / autorefresh / line counter)
build vsyncprobe jb/vsyncprobe.c
# read-only: each process's data container as the kernel's Sandbox stand-in answers it (0201)
build sbpath jb/sbpath.c
# containers by signing identity for the Sandbox stand-in (0202): /var/local/bin/sweet-containers, job com.sweet.containers
build sweet-containers jb/sweet-containers.c -framework CoreFoundation
# iOS's brightness slider / Night Shift -> DSPP PCC (install /var/local/bin/sweet-displayd; job com.sweet.displayd)
build sweet-displayd jb/sweet-displayd.m -fobjc-arc -framework Foundation
codesign -f -s - --entitlements jb/sweet-displayd-ents.plist out/sweet-displayd
# why MPS refuses the Metal device (photo / Pride wallpapers crash in MPSAutoCache): /var/local/bin/mpsprobe
build mpsprobe jb/mpsprobe.m -fobjc-arc -framework Foundation -framework Metal
# why OpenGL ES apps fail (Balatro, Geometry Dash, Angry Birds): EAGLContext / GLEngine / AppleMetalGLRenderer, step by step
build glprobe jb/glprobe.m -fobjc-arc -framework Foundation -framework Metal -framework OpenGLES -framework IOKit -Wno-deprecated-declarations
# an app's App Store receipt refresh answered as cancelled, without iOS's Apple Account sheet (Balatro): /usr/lib/libsweet-skquiet.dylib
build libsweet-skquiet.dylib jb/skquiet.m -fobjc-arc -dynamiclib -install_name /usr/lib/libsweet-skquiet.dylib -framework Foundation -Wl,-not_for_dyld_shared_cache
# which IOSurfaces exist (size, format, MB, in use) against SweetSurface's 1.5 GB cap: /var/local/bin/surfcensus
build surfcensus jb/surfcensus.m -fobjc-arc -framework Foundation -framework IOSurface
# does VideoToolbox give decoded frames back (YouTube: IOSurfaces grew to the cap)? /var/local/bin/vtleak FILE [WxH]
build vtleak jb/vtleak.m -fobjc-arc -framework Foundation -framework AVFoundation -framework CoreMedia -framework CoreVideo \
	-framework VideoToolbox -framework IOSurface -framework Metal
# why +[IOSurface bs_IOSurfaceWithWidth:height:options:] returns nil in PosterBoard (black wallpaper): /var/local/bin/surfprobe
build surfprobe jb/surfprobe.m -fobjc-arc -framework Foundation -framework IOSurface -framework IOKit
# Bluetooth step 1, read-only: WCN3990 UART (QUP wrapper 2 SE3) clocks, pins and engine: /var/local/bin/btprobe
build btprobe bt/btprobe.c wland/pmem.c -Iwland
build pmemtest wland/pmemtest.c     # 2026-11-26: /dev/pmem direct-map crash finder (reads only)
# Bluetooth step 2: WCN3990 over its UART (clock, pins, GENI UART, power pulses, first HCI): /var/local/bin/btuart
build btuart bt/btuart.c wland/pmem.c -Iwland
# Bluetooth part 2: bluetoothd / BlueTool <-> WCN3998 through a pty at /dev/cu.bluetooth: /var/local/bin/btbridge
build btbridge bt/btbridge.c wland/pmem.c -Iwland -Ibt
# A2DP: what the kernel answers to bluetoothd's user-pipe Skywalk nexus (research/bluetooth/a2dp-skywalk.md)
build nxprobe bt/nxprobe.c
# nxprobe-bt: the same, signed with bluetoothd's entitlements (bt/bluetoothd-ents.plist, dumped from the iOS root
# with `codesign -d --entitlements :- .../usr/sbin/bluetoothd`), to run as mobile like bluetoothd
if [ -f bt/bluetoothd-ents.plist ]; then
	$CC -o out/nxprobe-bt bt/nxprobe.c && codesign -f -s - --entitlements bt/bluetoothd-ents.plist out/nxprobe-bt && echo out/nxprobe-bt
fi
# Wi-Fi: ios-flame's wland (userland/wland/README.md): modem + WLFW + WCN3990 radio from userland over /dev/pmem
(cd wland && $CC -Wno-unused-parameter -o ../out/wland wland.c smem.c pmem.c glink.c link.c qmi.c rmtfs.c pdmapper.c \
	tftp.c scm.c wlfw.c radio.c ipnet.c bridge.c dms.c gnss.c mdm.c gps5g.c -framework IOKit -framework CoreFoundation) && codesign -f -s - out/wland && echo out/wland
# Audio from the Guacamole branch: ADSP/APR playback daemon, TFA9874 amp controller, and Hakios HAL plugin.
# SweetCodec publishes the HAL mix through /var/local/pcm.ring; adspd feeds it to the ADSP ASM stream.
build adspd adsp/adspd.c adsp/edge.c wland/smem.c wland/qmi.c wland/pmem.c -Iwland -Wno-unused-parameter
build slpid adsp/adspd.c adsp/edge.c wland/smem.c wland/qmi.c wland/pmem.c -Iwland -Wno-unused-parameter -DSLPI   # 2026-11-30: sensor DSP
# 2026-11-30: Wi-Fi Reset app (wland starts over and reloads the modem); /Applications/WlandReset.app, then lsreg
mkdir -p out/WlandReset.app
$CC -fobjc-arc -o out/WlandReset.app/WlandReset wlandreset/main.m -framework UIKit -framework Foundation
cp wlandreset/Info.plist out/WlandReset.app/Info.plist
codesign -f -s - out/WlandReset.app && echo out/WlandReset.app
build tfa adsp/tfa.c wland/pmem.c -Iwland -Wno-unused-parameter
sh audio/build.sh
# Alert Slider pins over /dev/pmem (upstream fc1dcb1; kernel side xnu 0264)
build slider jb/slider.c
# the flashlight (ProjectRelish scripts/ios/flashlight-install.sh)
build torchd jb/torchd.c wland/pmem.c -Iwland -fblocks
# Files app / Safari downloads (upstream f0c75ce): fileproviderd with libsweet-fpfs (HFS taken as FPFS-eligible).
# Phone: /var/local/bin/fpwrap, /var/local/lib/libsweet-fpfs.dylib, job com.apple.FileProvider -> fpwrap
build fpwrap jb/fpwrap.c
build libsweet-fpfs.dylib jb/fpfs.m -fobjc-arc -dynamiclib -install_name /var/local/lib/libsweet-fpfs.dylib \
	-framework Foundation -Wl,-not_for_dyld_shared_cache
# from ios-flame (userland/flame/README.md): LaunchServices registration, unified log stream
build lsreg flame/lsreg.m -fobjc-arc -framework Foundation -framework MobileCoreServices
codesign -f -s - --entitlements flame/lsreg-ents.plist out/lsreg
build oslog flame/oslog.m -fobjc-arc -framework Foundation
build sbprobe jb/sbprobe.m -fobjc-arc -framework Foundation
build caprobe jb/caprobe.c -framework CoreFoundation -framework IOSurface
build nosim jb/nosim.m -fobjc-arc -framework Foundation
codesign -f -s - --entitlements jb/tsample.plist out/nosim
# 2026-11-30: spinwatch (locationd spinning a core after boot: killed after 30 s above 85 %), com.sweet.spinwatch
build spinwatch jb/spinwatch.c
codesign -f -s - --entitlements jb/tsample.plist out/spinwatch
# locationd's simulation interface test (GPS through the modem, step 1): simloc LAT LON [ACC] | simloc stop
build simloc jb/simloc.m -fobjc-arc -framework Foundation -framework CoreLocation
codesign -f -s - --entitlements jb/simloc-ents.plist out/simloc
# sweet-gnssfeed: the modem's GNSS fixes (wland gnss.c -> /var/local/gnss.fix) into locationd's simulation interface
build sweet-gnssfeed jb/sweet-gnssfeed.m -fobjc-arc -framework Foundation -framework CoreLocation
codesign -f -s - --entitlements jb/simloc-ents.plist out/sweet-gnssfeed
# sweet-bars: fake cellular signal bars through SystemStatus' status-bar-overrides domain (probe | daemon on /var/local/bars.conf)
build sweet-bars jb/sweet-bars.m -fobjc-arc -framework Foundation -framework Security
codesign -f -s - --entitlements jb/sweet-bars-ents.plist out/sweet-bars
codesign -f -s - --entitlements flame/oslog-ents.plist out/oslog
build netsvc flame/netsvc.m -fobjc-arc -framework Foundation -framework SystemConfiguration
codesign -f -s - --entitlements flame/netsvc-ents.plist out/netsvc
build nettest flame/nettest.m -fobjc-arc -framework Foundation
# a network service for en0 (preferences.plist from before 0139 has none)
build wifisvc wifisvc/wifisvc.c -framework CoreFoundation -framework SystemConfiguration
codesign -f -s - --entitlements wifisvc/entitlements.plist out/wifisvc
# G3: needs userland/mesa/mk-mesa.sh first (libOSMesa.8.dylib + headers)
MESA=mesa/build
if [ -f $MESA/out/libOSMesa.8.dylib ]; then
	# libOSMesa is @rpath/...: next to the test, or in /usr/lib for libsweet-gl
	build osmesa-triangle gputest/osmesa-triangle.c -I$MESA/mesa-25.0.7/include $MESA/out/libOSMesa.8.dylib \
		-Wl,-rpath,@executable_path
	cp $MESA/out/libOSMesa.8.dylib out/
	# G4: EAGLContext on Mesa for backboardd (eagl.c: HackiOS via topaz, MIT)
	# 0191: the gl* names iOS's OpenGLES exports (from the SDK's .tbd), for the app interposers
	grep -o '_gl[A-Za-z0-9_]*' "$SDK/System/Library/Frameworks/OpenGLES.framework/OpenGLES.tbd" | sed 's/^_//' | sort -u \
		> out/opengles-exports.txt
	python3 gpu/mkeagl.py gpu/eagl_slots.txt $MESA/out/gl.xml $MESA/out/exported-gl.txt gpu/eagl.c \
		out/opengles-exports.txt > out/eagl_gen.h
	build libsweet-gl.dylib gpu/eagl.c gpu/gl_osmesa.c -dynamiclib -install_name /usr/lib/libsweet-gl.dylib \
		-Iout -Igpu -I$MESA/mesa-25.0.7/include $MESA/out/libOSMesa.8.dylib -Wl,-rpath,/usr/lib \
		-Wl,-not_for_dyld_shared_cache -Wno-unused-but-set-variable \
		-framework OpenGLES -framework IOKit -framework IOSurface -framework CoreFoundation -lobjc
	# 0193: gpu/nullal.c: a silent OpenAL stand-in when the real device does not open (the port has no audio).
	# 0191: OpenGL ES for apps: OpenGLES.framework's gl* exports interposed onto the thread's eagl table.
	# Linked against OpenGLES only (no Mesa), so the interposed names are iOS's. An app loads it via
	# tools/insert-dylib.py APP_BINARY /usr/lib/libsweet-glapp.dylib.
	build libsweet-glapp.dylib gpu/glapp.c gpu/nullal.c -dynamiclib -install_name /usr/lib/libsweet-glapp.dylib -Iout \
		out/libsweet-gl.dylib -Wl,-not_for_dyld_shared_cache -Wno-unused-function -Wno-unused-parameter \
		-framework OpenGLES -framework OpenAL -Wl,-U,_sweet_gl_current_table -Wno-deprecated-declarations
else
	echo "skipped osmesa-triangle: run userland/mesa/mk-mesa.sh"
fi
# 2026-11-27: OpenGL ES for apps on ANGLE (OpenGL ES 1/2/3 on Vulkan, straight to Turnip; no Metal, no Apple renderer).
# ANGLE_OUT: libEGL.dylib + libGLESv2.dylib as Codex builds them (work/angle/out-ios); ANGLE_SRC: ANGLE's checkout (the
# Khronos gl.xml in its third_party/OpenGL-Registry gives the prototypes; ANGLE_GLXML to name another). Out: out/angle/libsweet-gl.dylib + libsweet-glapp.dylib (same install names as the
# Mesa ones: install one pair or the other) and out/angle/libEGL.dylib + libGLESv2.dylib, renamed /usr/lib/angle/....
ANGLE_OUT=${ANGLE_OUT:-../../angle/out-ios}
ANGLE_SRC=${ANGLE_SRC:-../../angle}
# the Khronos registry ANGLE carries (third_party/OpenGL-Registry), or ANGLE_GLXML
ANGLE_GLXML=${ANGLE_GLXML:-$(ls "$ANGLE_SRC"/src/third_party/OpenGL-Registry/src/xml/gl.xml "$ANGLE_SRC"/third_party/OpenGL-Registry/src/xml/gl.xml "$ANGLE_SRC"/angle/third_party/OpenGL-Registry/src/xml/gl.xml "$ANGLE_SRC"/scripts/gl.xml 2>/dev/null | head -1)}
if [ -f "$ANGLE_OUT/libGLESv2.dylib" ] && [ -f "$ANGLE_OUT/libEGL.dylib" ] && [ -f "$ANGLE_GLXML" ]; then
	mkdir -p out/angle
	for lib in libEGL libGLESv2; do
		cp "$ANGLE_OUT/$lib.dylib" out/angle/$lib.dylib
		install_name_tool -id /usr/lib/angle/$lib.dylib out/angle/$lib.dylib
	done
	install_name_tool -change "$(otool -L out/angle/libEGL.dylib | awk '/libGLESv2/ {print $1; exit}')" \
		/usr/lib/angle/libGLESv2.dylib out/angle/libEGL.dylib 2>/dev/null || true
	codesign -f -s - out/angle/libEGL.dylib out/angle/libGLESv2.dylib
	[ -f out/opengles-exports.txt ] || grep -o '_gl[A-Za-z0-9_]*' "$SDK/System/Library/Frameworks/OpenGLES.framework/OpenGLES.tbd" | \
		sed 's/^_//' | sort -u > out/opengles-exports.txt
	nm -gU out/angle/libGLESv2.dylib | awk '$3 ~ /^_gl/ {print substr($3, 2)}' | sort -u > out/angle/exported-gl.txt
	python3 gpu/mkeagl.py gpu/eagl_slots.txt "$ANGLE_GLXML" out/angle/exported-gl.txt gpu/eagl.c \
		out/opengles-exports.txt > out/angle/eagl_gen.h
	build angle/libsweet-gl.dylib gpu/eagl.c gpu/gl_angle.c -dynamiclib -install_name /usr/lib/libsweet-gl.dylib \
		-Iout/angle -Igpu out/angle/libGLESv2.dylib -Wl,-not_for_dyld_shared_cache \
		-Wno-unused-but-set-variable -framework OpenGLES -framework IOKit -framework IOSurface -framework CoreFoundation -lobjc
	build angle/libsweet-glapp.dylib gpu/glapp.c gpu/nullal.c -dynamiclib -install_name /usr/lib/libsweet-glapp.dylib \
		-Iout/angle out/angle/libsweet-gl.dylib -Wl,-not_for_dyld_shared_cache -Wno-unused-function -Wno-unused-parameter \
		-framework OpenGLES -framework OpenAL -Wl,-U,_sweet_gl_current_table -Wno-deprecated-declarations
else
	echo "skipped ANGLE OpenGL ES: no $ANGLE_OUT/libGLESv2.dylib + libEGL.dylib, or no gl.xml (set ANGLE_GLXML)"
fi
