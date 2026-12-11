#!/bin/sh
# Build ExampleIPB.videodecoder (sweet_vtdec.c: H.264 / HEVC for VideoToolbox on FFmpeg) for iOS 27, arm64e (PAC-lowered:
# Kryo 485 has no FEAT_PAuth) + arm64. FFmpeg: libavcodec + libavutil as Codex builds them (FFMPEG, default
# work/ffmpeg/out-ios: universal dylibs with install names /usr/lib/sweet-ffmpeg/..., headers in include/).
#   userland/vtplugin/build.sh   -> userland/out/vtplugin/ExampleIPB.videodecoder (+ libavcodec / libavutil copies)
# On the phone: /System/Library/VideoDecoders/ExampleIPB.videodecoder (a plain dylib file, not a bundle) and
# /usr/lib/sweet-ffmpeg/libavcodec.dylib + libavutil.dylib. ios-sweet, MIT.
set -e
cd "$(dirname "$0")/.."
FFMPEG=${FFMPEG:-../../ffmpeg/out-ios}
SDK=$(xcrun --sdk iphoneos --show-sdk-path)
OUT=out/vtplugin
mkdir -p $OUT
# VideoToolbox's / CoreMedia's plugin interface is not in the SDK's .tbd files: found at load time
PRIVATE="-Wl,-U,_CMDerivedObjectCreate -Wl,-U,_CMBaseObjectGetDerivedStorage -Wl,-U,_VTVideoDecoderGetClassID \
 -Wl,-U,_VTRegisterVideoDecoderWithInfo -Wl,-U,_VTDecoderSessionSetPixelBufferAttributes \
 -Wl,-U,_VTDecoderSessionCreatePixelBuffer -Wl,-U,_VTDecoderSessionEmitDecodedFrame \
 -Wl,-U,_kVTVideoDecoder_IsHardwareAccelerated -Wl,-U,_kVTVideoDecoderInfo_Rating"
for arch in arm64e arm64; do
	xcrun --sdk iphoneos clang -arch $arch -mios-version-min=16.0 -isysroot "$SDK" -O2 -Wall -Wextra -Wno-unused-parameter \
		-dynamiclib -install_name /System/Library/VideoDecoders/ExampleIPB.videodecoder \
		-I"$FFMPEG/include" "$FFMPEG/libavcodec.dylib" "$FFMPEG/libavutil.dylib" \
		-framework CoreFoundation -framework CoreMedia -framework CoreVideo -framework VideoToolbox $PRIVATE \
		-Wl,-not_for_dyld_shared_cache -o $OUT/ExampleIPB.videodecoder.$arch vtplugin/sweet_vtdec.c
done
lipo -create -output $OUT/ExampleIPB.videodecoder $OUT/ExampleIPB.videodecoder.arm64e $OUT/ExampleIPB.videodecoder.arm64
rm -f $OUT/ExampleIPB.videodecoder.arm64e $OUT/ExampleIPB.videodecoder.arm64
codesign -f -s - $OUT/ExampleIPB.videodecoder
python3 ../tools/pac/lower-macho.py $OUT/ExampleIPB.videodecoder
cp "$FFMPEG/libavcodec.dylib" "$FFMPEG/libavutil.dylib" $OUT/
lipo -info $OUT/ExampleIPB.videodecoder
nm -gU $OUT/ExampleIPB.videodecoder | grep ExampleIPBDecoderRegister
echo "$OUT/ExampleIPB.videodecoder"
