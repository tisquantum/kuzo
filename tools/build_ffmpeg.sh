#!/bin/bash
# Builds the part of FFmpeg that Kuzo uses (MPEG-2 video for the game's movies)
# as shared LGPL libraries, from the FFmpeg project's own source release:
#     tools/build_ffmpeg.sh <folder>
# So a release holds nobody else's build of it, and on Linux doesn't depend on
# the versions a distribution has. On Windows, CMake runs this by itself through
# tools/build_ffmpeg_windows.cmd, which adds Visual C++ and MSYS2.
set -euo pipefail
version=7.1.1
sha256=733984395e0dbbe5c046abda2dc49a5544e7e0e1e2366bba849222ae9e3a03b1
system=()
case "$(uname -s)" in
    MSYS* | MINGW* | CYGWIN*)
        to=$(cygpath -u "$1")
        system=(--toolchain=msvc)
        ;;
    *)
        to=$(realpath -m "$1")
        system=(--extra-ldflags='-Wl,-rpath,\$$ORIGIN')
        ;;
esac
for tool in make nasm; do
    command -v $tool > /dev/null || { echo "build_ffmpeg.sh: $tool not found" >&2; exit 1; }
done
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cd "$work"
curl -sSfL --retry 3 -o ffmpeg.tar.xz "https://ffmpeg.org/releases/ffmpeg-$version.tar.xz"
echo "$sha256  ffmpeg.tar.xz" | sha256sum -c
tar -xf ffmpeg.tar.xz --strip-components=1
./configure --prefix="$to" --enable-shared --disable-static --disable-programs --disable-doc --disable-autodetect \
    --disable-everything --disable-avdevice --disable-avfilter --disable-network --enable-decoder=mpeg1video,mpeg2video \
    --enable-parser=mpegvideo --enable-demuxer=mpegps,mpegvideo "${system[@]}" > configure.txt 2>&1 ||
    { tail -n 20 configure.txt ffbuild/config.log >&2; exit 1; }
make -j"$(nproc)" > make.txt 2>&1 || { tail -n 40 make.txt >&2; exit 1; }
make install > /dev/null
