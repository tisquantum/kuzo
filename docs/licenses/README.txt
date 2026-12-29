Kuzo is under the GPL-3.0 (LICENSE.md). It uses these, each under its own license in this folder:

raylib, Dear ImGui, rlImGui, volk   built into kuzo.exe
fmt, toml11, ELFIO, rabbitizer,
  libdwarf                          built into kit/ps2_recomp.exe
Clang and LLD 23.1.3 (LLVM)         kit/bin and kit/lib, unchanged files from
                                    https://github.com/llvm/llvm-project/releases
FFmpeg 7.1 (LGPL 2.1 or later)      avcodec, avutil, swscale, swresample
libwebp, libjxl, brotli, zlib       loaded by FFmpeg

The FFmpeg files are the unchanged "lgpl-amd64-shared" build n7.1-241205 from
https://github.com/System233/ffmpeg-msvc-prebuilt, and can be replaced with your own.
FFmpeg's source: https://github.com/FFmpeg/FFmpeg/tree/n7.1

On Linux the same, without ".exe", and:
Clang and LLD                       from the same page, with their symbol tables removed
FFmpeg 7.1.1 (LGPL 2.1 or later)    lib, built by tools/build_ffmpeg_linux.sh in Kuzo's source; can be
                                    replaced with your own. Without libwebp, libjxl, brotli and zlib
FFmpeg's source: https://ffmpeg.org/releases/ffmpeg-7.1.1.tar.xz
