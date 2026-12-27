#!/bin/bash
set -euo pipefail
: "${FF:?Set FF to the path of the FFmpeg 7.1.6 sources}" "${LLVM:?Set LLVM to llvm-mingw bin path}"
export PATH="$LLVM:$PATH"
out="${1:?ffmpeg output directory}"
mkdir -p "$out";cd "$out"
if [[ ! -f ffbuild/config.mak ]];then
 "$FF/configure" --enable-cross-compile --arch=aarch64 --target-os=mingw32 \
 --cross-prefix=aarch64-w64-mingw32- --cc=aarch64-w64-mingw32-clang --cxx=aarch64-w64-mingw32-clang++ --ar=llvm-ar --ranlib=llvm-ranlib --nm=llvm-nm --strip=llvm-strip \
 --disable-autodetect --disable-everything --disable-network --disable-programs --disable-doc --disable-avdevice --disable-avfilter --disable-postproc --disable-swscale --disable-debug \
 --enable-static --disable-shared --enable-decoder=h264,aac --enable-hwaccel=h264_d3d11va,h264_d3d11va2 --enable-d3d11va --enable-demuxer=mov,h264 --enable-parser=h264,aac --enable-protocol=file --enable-swresample --disable-iconv --disable-schannel --disable-sdl2
fi
grep -q '^#define CONFIG_H264_D3D11VA2_HWACCEL 1' config_components.h
grep -q "^#define CONFIG_H264_D3D11VA_HWACCEL 1" config_components.h
nice -n 12 gmake -j2
