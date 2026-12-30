# Kuzo

The Mark of Kri (PlayStation 2), recompiled for Windows and Linux. Bring your own disc.

1. Copy your disc to an `.iso` file. It has to be the USA release, SCUS-97140.
2. Start `kuzo.exe` (Linux: `kuzo`) and pick the `.iso`, or drop it on the window.
3. Press Build and Play. The first time, Kuzo builds the game from your disc, which takes a
   few minutes. After that, Play starts it right away.

You need a processor with AVX2, a graphics card with Vulkan 1.2, and one of these:

- 64-bit Windows 10 (version 1903) or newer
- 64-bit Linux with glibc 2.35 or newer (Ubuntu 22.04, Debian 13, SteamOS 3.6 and later ones) and X11 or
  XWayland. The Vulkan driver has to have `VK_EXT_fragment_shader_interlock`: Mesa 23.2 or newer, or
  NVIDIA's own driver.

The first build needs 1.5 GB of free disk space for a while.

Keep the `kit` folder next to `kuzo.exe` (on Linux also `lib`): it holds what builds the game.

- F2, or Select + R3 on a controller: settings (volume is under Game), and quitting
- Alt+Enter: full screen
- F3: frame rate counter
- F12: screenshot

When there is a new version, the launcher says so, and Update installs it. To see whether there is one
it asks GitHub when it opens; you can turn that off in Settings, under Game.

For more depth, turn on ambient occlusion and bump maps in Settings, under Display. They keep the game's
painted look, and work without ray tracing.

Ray tracing (Windows, experimental): in Settings, under Display, "Get ray tracing" downloads NVIDIA's RTX
Remix (232 MB, 1 GB of free space while it installs). It needs a graphics card with ray tracing and a
current driver. The first start takes a while longer. Alt+X opens Remix's own menu, for quality and DLSS.
The game shows only what is in view, so shadows and light from things behind the camera can be missing.

Saves, settings, screenshots and logs are in `%LOCALAPPDATA%\Kuzo`, on Linux in
`~/.local/share/kuzo`. To keep them next to the
program, put an empty file named `portable.txt` beside `kuzo.exe`.

The Linux version is new and has only been tested by its developer on a software renderer, so please
report how it goes: https://github.com/tisquantum/kuzo/issues, with your distribution, your graphics
card and the newest file from `logs`. A DualSense's adaptive triggers, touchpad and finer haptics work
on Windows only so far; on Linux it rumbles like other controllers.

Kuzo is a fan project. It isn't connected to Sony, and has no files from the disc in it.
Source: https://github.com/tisquantum/kuzo (GPL-3.0)
