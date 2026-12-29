#!/bin/bash
# Builds the part of FFmpeg that Kuzo uses (MPEG-2 video for the game's movies)
# as shared LGPL libraries, so a Linux release doesn't depend on the versions a
# distribution has:   tools/build_ffmpeg_linux.sh <folder>
set -euo pipefail
version=7.1.1
sha256=733984395e0dbbe5c046abda2dc49a5544e7e0e1e2366bba849222ae9e3a03b1
to=$(realpath -m "$1")
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
curl -sSfL -o ffmpeg.tar.xz "https://ffmpeg.org/releases/ffmpeg-$version.tar.xz"
echo "$sha256  ffmpeg.tar.xz" | sha256sum -c
tar -xf ffmpeg.tar.xz --strip-components=1
./configure --prefix="$to" --enable-shared --disable-static --disable-programs --disable-doc --disable-autodetect \
    --disable-everything --disable-avdevice --disable-avfilter --disable-network --enable-decoder=mpeg1video,mpeg2video \
    --enable-parser=mpegvideo --enable-demuxer=mpegps,mpegvideo --extra-ldflags='-Wl,-rpath,\$$ORIGIN' > /dev/null
make -j"$(nproc)" > /dev/null
make install > /dev/null
