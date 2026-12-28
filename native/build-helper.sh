#!/usr/bin/env bash
# Links parley-capture.exe against the static FFmpeg made by build-ffmpeg.sh (MSYS2 UCRT64 shell).
# Usage: build-helper.sh <work dir> <output exe>
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
export PKG_CONFIG_PATH="$1/ff/lib/pkgconfig:${PKG_CONFIG_PATH:-}"
LIBS="$(pkg-config --static --libs libavfilter libavformat libavcodec libswscale libavutil)"
# libx265 asks for the shared libgcc, which no user has: always take the static one.
LIBS="${LIBS//-lgcc_s/-lgcc_eh}"
g++ -std=c++20 -O2 -s -static -static-libgcc -static-libstdc++ -Wall -Wno-missing-field-initializers -I"$1/ff/include" "$HERE/capture.cpp" -o "$2" \
  -Wl,--start-group $LIBS -Wl,--end-group -lstdc++ -ldwmapi -lavrt -lwinmm -lgdi32 -lole32 -ldxgi -lruntimeobject -luuid
ls -la "$2"
# Only DLLs that come with Windows may be needed, or it won't start on other PCs.
if objdump -p "$2" | grep "DLL Name" | grep -iE "lib(gcc|stdc|winpthread|av|sw|x26)"; then echo "needs a DLL that Windows doesn't have" >&2; exit 1; fi
