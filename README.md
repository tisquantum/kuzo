<p align="center"><img src="docs/art/kuzo-banner.png" alt="Kuzo the raven on a perch in front of a low sun, an old amulet hanging from his beak" width="100%"></p>

<p align="center">
<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>
</p>

Kuzo runs *The Mark of Kri* (PlayStation 2, 2002) on your PC. The game's code is recompiled to a
native program, with a Vulkan renderer. It's named after Rau's raven, who flies ahead and tells you
what's around the corner.

You need your own copy of the game. There are no game files here.

## Play

1. Copy your disc to an `.iso` file. It has to be the USA release, serial **SCUS-97140**.
2. Start `kuzo.exe` and pick the `.iso`, or drop it on the window.
3. Press Play.

There is no release to download yet. Until there is, [build it](#build-it).

You need 64-bit Windows 10 (version 1903) or newer, a processor with AVX2, and a graphics card with
Vulkan 1.2. Kuzo has only been run on Windows.

## What it does

- **Higher frame rates.** The game itself runs at the rate you pick, at its normal speed. No frames
  are made up in between.
- **Sharper picture**, up to 8 times the original resolution.
- **Widescreen**, from 16:10 to 32:9, that shows more of the world.
- **A modern camera** on the right stick if you want one. Hold L3 and the stick sweeps Rau's
  targeter as it always did.
- **Controllers.** Every button can be changed. A DualSense gets haptics (over USB), adaptive triggers and
  the touchpad as a targeter. Button pictures in the game follow the controller you're holding.
- **Sound** from the game's own sound driver, running on an emulated PlayStation 2 sound chip.
- **Keyboard and mouse**, full screen, screenshots, pausing when you switch windows, and skipping
  logos and movies.

| In the game | |
| --- | --- |
| F2, or Select + R3 | Settings, and quitting |
| Alt+Enter, F11 | Full screen |
| F3 | Frame rate counter |
| F12 | Screenshot |

## Where your files go

Saves, settings, screenshots and logs are in `%LOCALAPPDATA%\Kuzo`. With an empty file named
`portable.txt` beside `kuzo.exe` they stay in that folder instead.

| Option | |
| --- | --- |
| `--iso <file>` or `--game <file or folder>` | Starts that copy right away |
| `--play` | Starts the copy you used last, without the launcher window |
| `--data <folder>` | Keeps saves, settings and everything else there |

[RecompLauncher](https://recomplauncher.com) can set Kuzo up for you: the release has a
[`recomplauncher.json`](recomplauncher.json) in it.

## Build it

The recompiled game code comes from your disc and isn't in this repository, so building takes your own
copy. You need Windows, Visual Studio 2022 with C++, CMake 3.21 and Python 3.

1. Unpack your disc image to `game/Mark of Kri, The (USA)/`, so that `SCUS_971.40`, `SYSTEM.CNF` and
   `BARB.WAD` are in it.
2. Build the recompiler and run it on the game's program:

   ```bat
   cmake -S . -B out/build
   cmake --build out/build --config Release --target ps2_recomp
   out\build\ps2xRecomp\Release\ps2_recomp.exe games\mark-of-kri\config.toml
   ```

3. Copy the generated `.cpp` files from `game/kri/output/` to `ps2xRuntime/src/runner/`, and the generated
   headers to `ps2xRuntime/include/`.
4. Configure again and build the game. The first time takes about an hour. The numbers at the end
   keep it from running out of memory.

   ```bat
   cmake -S . -B out/build
   cmake --build out/build --config Release --target ps2EntryRunner -- -m:2 -p:CL_MPCount=2
   ```

`python tools/package.py 0.1.0` packs the result as a release zip.

`register_functions.cpp` is an empty stand-in in the repository. Run
`git update-index --skip-worktree ps2xRuntime/src/runner/register_functions.cpp` so that git leaves your
generated one alone.

## What's here

| | |
| --- | --- |
| `ps2xRecomp`, `ps2xAnalyzer` | The recompiler: PlayStation 2 code to C++ |
| `ps2xRuntime` | What the game runs on: memory, graphics, input, the launcher |
| `ps2xIOP` | The PlayStation 2's second processor |
| `games/mark-of-kri` | The recompiler's settings for this game, and a list of where its functions are |
| `docs/art` | Kuzo himself, and the script that draws him |

## Thanks

Kuzo is built on [PS2Recomp](https://github.com/ran-j/PS2Recomp) by ran-j and its contributors. Its own
documentation is in [docs/PS2RECOMP.md](docs/PS2RECOMP.md). It also uses
[raylib](https://www.raylib.com), [Dear ImGui](https://github.com/ocornut/imgui),
[volk](https://github.com/zeux/volk) and [FFmpeg](https://ffmpeg.org).

A fan project under the [GPL-3.0](LICENSE). It isn't connected to or endorsed by Sony Interactive
Entertainment, which owns *The Mark of Kri*.
