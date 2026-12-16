#!/usr/bin/env bash
# Links parley-capture.exe against the static FFmpeg made by build-ffmpeg.sh (MSYS2 UCRT64 shell).
# Usage: build-helper.sh <work dir> <output exe>
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
export PKG_CONFIG_PATH="$1/ff/lib/pkgconfig:${PKG_CONFIG_PATH:-}"
LIBS="$(pkg-config --static --libs libavfilter libavformat libavcodec libswscale libavutil)"
g++ -std=c++20 -O2 -s -static -Wall -Wno-missing-field-initializers -I"$1/ff/include" "$HERE/capture.cpp" -o "$2" \
  -Wl,--start-group $LIBS -Wl,--end-group -lstdc++ -ldwmapi -lavrt -lwinmm -lgdi32 -lole32 -ldxgi -lruntimeobject -luuid
ls -la "$2"
