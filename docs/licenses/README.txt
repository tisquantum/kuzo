Kuzo is under the GPL-3.0 (LICENSE.md). It uses these, each under its own license in this folder:

raylib, Dear ImGui, rlImGui, volk   built into kuzo.exe
FFmpeg 7.1 (LGPL 2.1 or later)      avcodec, avutil, swscale, swresample
libwebp, libjxl, brotli, zlib       loaded by FFmpeg

The FFmpeg files are the unchanged "lgpl-amd64-shared" build n7.1-241205 from
https://github.com/System233/ffmpeg-msvc-prebuilt, and can be replaced with your own.
FFmpeg's source: https://github.com/FFmpeg/FFmpeg/tree/n7.1
