#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
: "${FF:?FFmpeg sources}" "${LLVM:?llvm-mingw bin}"
export PATH="$LLVM:$PATH"
inc=$(dirname "$(command -v node)")/../include/node
out="$1"
cc=aarch64-w64-mingw32-clang
: "${MESA:?Mesa Switch WOA tree}" "${HEADERS:?Prepared ARM64 WDK headers from build_tgd3d.py}"
mkdir -p app
nv="$MESA/src/nouveau"
kmt="$nv/vulkan/nvkmd/windows"
python3 tools/tegra-ffmpeg.py "$FF" "$out/tegra-h264.c"
"$cc" -std=c11 -O2 -DNDEBUG -DHAVE_AV_CONFIG_H -D_WIN32_WINNT=0x0A00 -I"$out" -I"$FF" -I"$FF/libavcodec" -Inative -I"$kmt" -I"$nv/tgd3d" -I"$MESA/tegra-x1-wddm/windows" -c "$out/tegra-h264.c" -o "$out/tegra-h264.o"
for src in "$kmt/kmt.c" "$kmt/nvdec_native.c" "$nv/nvdec/nvdec_sha256.c" "$nv/tgd3d/tgd3d_h264_map.c";do
 "$cc" -std=c11 -O2 -DNDEBUG -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -isystem "$HEADERS" -c "$src" -o "$out/$(basename "$src" .c).o"
done
"$cc" -std=c11 -Wall -Wextra -Werror -DNDEBUG -O2 -I"$inc" -I"$out" -I"$FF" -c native/nvdec.c -o "$out/nvdec.o"
{ echo 'LIBRARY electron.exe'; echo EXPORTS; llvm-nm -u "$out/nvdec.o" | awk '/ U napi_/ {print $NF}'; } >"$out/electron.def"
llvm-dlltool -m arm64 -d "$out/electron.def" -l "$out/libelectron.a"
"$cc" -shared -Wl,--no-insert-timestamp -s -o app/nvdec.node "$out/nvdec.o" "$out"/{tegra-h264,kmt,nvdec_native,nvdec_sha256,tgd3d_h264_map}.o "$out/libelectron.a" \
 "$out"/libavformat/libavformat.a "$out"/libavcodec/libavcodec.a "$out"/libswresample/libswresample.a "$out"/libavutil/libavutil.a \
 -lgdi32 -ldxgi -lole32 -luser32 -lbcrypt
file app/nvdec.node
