Kuzo is under the GPL-3.0 (LICENSE.md). It uses these, each under its own license in this folder:

raylib, Dear ImGui, rlImGui, volk   built into kuzo.exe
fmt, toml11, ELFIO, rabbitizer,
  libdwarf                          built into kit/ps2_recomp.exe
Clang and LLD 23.1.3 (LLVM)         kit/bin and kit/lib, unchanged files from
                                    https://github.com/llvm/llvm-project/releases
FFmpeg 7.1.1 (LGPL 2.1 or later)    avcodec, avutil, swscale, built by
                                    tools/build_ffmpeg.sh in Kuzo's source from FFmpeg's
                                    own release; can be replaced with your own

FFmpeg's source: https://ffmpeg.org/releases/ffmpeg-7.1.1.tar.xz

NVIDIA RTX Remix isn't part of Kuzo. If you ask for ray tracing, it is downloaded from
https://github.com/NVIDIAGameWorks/rtx-remix/releases with its own licenses.

On Linux the same, without ".exe", and:
Clang and LLD                       from the same page, with their symbol tables removed
FFmpeg                              in the folder lib, with avformat and swresample
