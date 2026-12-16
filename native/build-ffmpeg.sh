#!/usr/bin/env bash
# Builds a tiny static FFmpeg (capture filters + the encoders Parley offers) in an MSYS2 UCRT64 shell.
# Usage: build-ffmpeg.sh <work dir without spaces>
set -euo pipefail
VER=9.0.3
HERE="$(cd "$(dirname "$0")" && pwd)"
WORK="$1"
mkdir -p "$WORK" && cd "$WORK"
[ -f ffmpeg-$VER.tar.xz ] || curl -fsSLO https://ffmpeg.org/releases/ffmpeg-$VER.tar.xz
[ -d ffmpeg-$VER ] || tar xf ffmpeg-$VER.tar.xz
cd ffmpeg-$VER
python "$HERE/patch-ffmpeg.py" .
./configure --prefix="$WORK/ff" --pkg-config-flags=--static --extra-ldflags=-static --extra-libs="-lstdc++ -lole32 -luuid -ladvapi32" \
  --enable-static --disable-shared --disable-autodetect --disable-everything --disable-programs --disable-doc --disable-network \
  --disable-debug --enable-gpl --enable-version3 --enable-small \
  --enable-d3d11va --enable-dxva2 --enable-nvenc --enable-ffnvcodec --enable-amf --enable-libvpl --enable-libx264 --enable-libx265 \
  --enable-encoder=h264_nvenc,hevc_nvenc,av1_nvenc,h264_amf,hevc_amf,av1_amf,h264_qsv,hevc_qsv,av1_qsv,libx264,libx265 \
  --enable-filter=gfxcapture,ddagrab,scale_d3d11,scale_qsv,vpp_qsv,hwdownload,hwupload,hwmap,format,scale,fps,null,color,testsrc2,buffer,buffersink \
  --enable-muxer=mp4,h264,hevc,ivf --enable-parser=h264,hevc,av1 --enable-demuxer=h264,hevc --enable-bsf=h264_mp4toannexb,hevc_mp4toannexb,av1_metadata,dump_extra,extract_extradata \
  --enable-protocol=file,pipe
make -j"$(nproc)" >/dev/null
make install >/dev/null
echo "FFmpeg ready in $WORK/ff"
