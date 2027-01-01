<p align="center"><img src="docs/art/kuzo-banner.png" alt="Kuzo the raven on a perch in front of a low sun, an old amulet hanging from his beak" width="100%"></p>

<p align="center">
<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>
</p>

Kuzo runs *The Mark of Kri* (PlayStation 2, 2002) on your PC. The game's code is recompiled to a
native program, with a Vulkan renderer. It's named after Rau's raven, who flies ahead and tells you
what's around the corner.

You need your own copy of the game. There are no game files here or in the releases: Kuzo builds the
game from your disc, on your PC.

## Play

1. Copy your disc to an `.iso` file. It has to be the USA release, serial **SCUS-97140**.
2. Download the [latest release](https://github.com/tisquantum/kuzo/releases/latest) and unpack it.
3. Start `kuzo.exe` (on Linux `kuzo`) and pick the `.iso`, or drop it on the window.
4. Press Build and Play. The first time, Kuzo translates the game's code from your disc and compiles it.
   That took under three minutes on an 8-core PC, and takes longer with fewer cores. After that, Play
   starts the game right away.

Windows may warn that the program is from an unknown publisher, because it isn't signed.

You need a processor with AVX2, a graphics card with Vulkan 1.2, and 64-bit Windows 10 (version 1903) or
newer, or 64-bit Linux with glibc 2.35 or newer. The first build needs 1.5 GB of free disk space for a
while, and keeps about 120 MB.

**Linux is new and needs testers.** It uses X11, or XWayland under Wayland, and a Vulkan driver with
`VK_EXT_fragment_shader_interlock` (Mesa 23.2 or newer, or NVIDIA's). It has been run with Mesa's
software renderer, but not yet on a real graphics card or a Steam Deck. Please
[report](https://github.com/tisquantum/kuzo/issues) how it goes, with your distribution, your graphics card
and the newest file from the `logs` folder.

## What it does

- **Higher frame rates.** The game itself runs at the rate you pick, at its normal speed. No frames
  are made up in between.
- **Sharper picture**, up to 8 times the original resolution.
- **More depth**, if you want it: ambient occlusion shades corners and folds, and bump maps give the painted
  surfaces some relief. Both are soft, to keep the game's painted look, and off to start with.
- **Widescreen**, from 16:10 to 32:9, that shows more of the world.
- **A modern camera** on the right stick if you want one. Hold L3 and the stick sweeps Rau's
  targeter as it always did.
- **Your own controls.** Every button, key and stick direction can be changed, and each stick, the mouse and the
  touchpad can move Rau, turn the camera or sweep the targeter.
- **Controllers.** A DualSense gets haptics (over USB), adaptive triggers and
  the touchpad as a targeter; on Linux it only rumbles so far. Button pictures in the game follow the controller you're holding.
- **Ray tracing**, if you want it: with NVIDIA's [RTX Remix](https://github.com/NVIDIAGameWorks/rtx-remix) the
  levels are lit by path tracing. It's experimental, for Windows and graphics cards with ray tracing, and a
  separate download from NVIDIA.
- **Updates:** on Linux the launcher installs new versions; on Windows it has a button for the download page.
- **Sound** from the game's own sound driver, running on an emulated PlayStation 2 sound chip.
- **Keyboard and mouse**, full screen, screenshots, pausing when you switch windows, and skipping
  logos and movies.

| In the game | |
| --- | --- |
| F2, or Select + R3 | Settings, and quitting |
| Alt+Enter, F11 | Full screen |
| F3 | Frame rate counter |
| F12 | Screenshot |
| Alt+X | RTX Remix's menu, with ray tracing on |

## Where your files go

Saves, settings, screenshots and logs are in `%LOCALAPPDATA%\Kuzo`, or `~/.local/share/kuzo` on Linux. With an empty file named
`portable.txt` beside `kuzo.exe` they stay in that folder instead.

| Option | |
| --- | --- |
| `--iso <file>` or `--game <file or folder>` | Starts that copy right away |
| `--play` | Starts the copy you used last, without the launcher window |
| `--prepare` | Only builds the game from the disc, without a window |
| `--data <folder>` | Keeps saves, settings and everything else there |

[RecompLauncher](https://recomplauncher.com) can set Kuzo up for you: the release has a
[`recomplauncher.json`](recomplauncher.json) in it.

## Build it

This builds Kuzo itself, not the game: `kuzo.exe` does that from your disc, as in the release. On
Windows you need Visual Studio 2022 with C++, CMake 3.21 and [LLVM](https://github.com/llvm/llvm-project/releases)
in its usual place (`C:\Program Files\LLVM`), which is where Kuzo finds Clang. The first build also makes
the few parts of [FFmpeg](https://ffmpeg.org) that the movies need, from its source. That takes a few minutes
and [MSYS2](https://www.msys2.org) with `pacman -S --needed make nasm diffutils`.

```bat
cmake -S . -B out/build -DCMAKE_BUILD_TYPE=Release
cmake --build out/build --config Release
out\build\ps2xRuntime\Release\ps2EntryRunner.exe
```

On Linux you need a C++20 compiler, CMake, pkg-config, the development files of FFmpeg, OpenGL and X11
(libX11, libXrandr, libXinerama, libXcursor, libXi), and `clang` and `ld.lld` in your `PATH` for building the game.

```sh
cmake -S . -B out/build -DCMAKE_BUILD_TYPE=Release
cmake --build out/build -j
out/build/ps2xRuntime/ps2EntryRunner
```

`python tools/package.py 0.4.1` packs it as a release, with Clang in it. Releases are made by
[GitHub Actions](.github/workflows/release.yml) from a tag.

What happens on the first Play: `ps2_recomp` turns the disc's program into C++, Clang compiles that, and
the result is `build/kuzo_game.dll` (`.so` on Linux) next to your saves. See `ps2xRuntime/src/lib/ps2_game_build.cpp`.

## What's here

| | |
| --- | --- |
| `ps2xRecomp`, `ps2xAnalyzer` | The recompiler: PlayStation 2 code to C++ |
| `ps2xRuntime` | What the game runs on: memory, graphics, sound, input, the launcher |
| `ps2xRuntime/kit` | The headers your PC compiles the game's code with |
| `ps2xIOP` | The PlayStation 2's second processor |
| `games/mark-of-kri` | The recompiler's settings for this game, and a list of where its functions are |
| `docs/art` | Kuzo himself, and the script that draws him |

## Thanks

Kuzo is built on [PS2Recomp](https://github.com/ran-j/PS2Recomp) by ran-j and its contributors. Its own
documentation is in [docs/PS2RECOMP.md](docs/PS2RECOMP.md). It also uses
[raylib](https://www.raylib.com), [Dear ImGui](https://github.com/ocornut/imgui),
[volk](https://github.com/zeux/volk) and [FFmpeg](https://ffmpeg.org). Releases come with
[Clang](https://clang.llvm.org), which builds the game.

A fan project under the [GPL-3.0](LICENSE). It isn't connected to or endorsed by Sony Interactive
Entertainment, which owns *The Mark of Kri*.
