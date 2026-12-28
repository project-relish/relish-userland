#!/bin/sh
# Builds ISP.mediacapture (userland/camera/README.md) into userland/out/ISP.mediacapture.
set -e
cd "$(dirname "$0")/.."
SDK=$(xcrun --sdk iphoneos --show-sdk-path)
mkdir -p out
# the GPU's part (camera_gpu.metal), as bytes in the bundle
G=$(mktemp -d /tmp/camgpu.XXXXXX); trap 'rm -rf "$G"' EXIT
xcrun --sdk iphoneos metal -mios-version-min=16.0 -o "$G/camera_gpu_metallib" camera/camera_gpu.metal ||
	{ echo "camera_gpu.metal did not build (no Metal compiler? xcodebuild -downloadComponent MetalToolchain)"; exit 1; }
(cd "$G" && xxd -i camera_gpu_metallib > camera_gpu_metallib.h)
xcrun --sdk iphoneos clang -arch arm64e -miphoneos-version-min=16.0 -isysroot "$SDK" -I"$G" \
	-O3 -Wall -Wno-unused-function -bundle \
	-framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework IOSurface -framework Metal -framework Foundation \
	-o out/ISP.mediacapture camera/camera_device.c camera/camera_isp.c camera/camera_pd.c camera/synth_camera.c camera/camera_source.c camera/capture_hooks.c camera/camera_gpu.m -lobjc
codesign -s - -f out/ISP.mediacapture
chmod 0755 out/ISP.mediacapture
echo out/ISP.mediacapture
