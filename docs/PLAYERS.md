# Kuzo

The Mark of Kri (PlayStation 2), recompiled for Windows. Bring your own disc.

1. Copy your disc to an `.iso` file. It has to be the USA release, SCUS-97140.
2. Start `kuzo.exe` and pick the `.iso`, or drop it on the window.
3. Press Build and Play. The first time, Kuzo builds the game from your disc, which takes a
   few minutes. After that, Play starts it right away.

You need 64-bit Windows 10 (version 1903) or newer, a processor with AVX2 and a graphics card
with Vulkan 1.2. The first build needs 1.5 GB of free disk space for a while.

Keep the `kit` folder next to `kuzo.exe`: it holds what builds the game.

- F2, or Select + R3 on a controller: settings (volume is under Game), and quitting
- Alt+Enter: full screen
- F3: frame rate counter
- F12: screenshot

Saves, settings, screenshots and logs are in `%LOCALAPPDATA%\Kuzo`. To keep them next to the
program, put an empty file named `portable.txt` beside `kuzo.exe`.

Kuzo is a fan project. It isn't connected to Sony, and has no files from the disc in it.
Source: https://github.com/tisquantum/kuzo (GPL-3.0)
