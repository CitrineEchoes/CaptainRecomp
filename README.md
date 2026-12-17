# CaptainRecomp

**CaptainRecomp** is a native PC port of *Captain Toad: Treasure Tracker* (Nintendo Switch, version
1.4.2) for Linux, with an experimental Windows version. It is made by static recompilation and built on your PC
from your own copy of the game.

> [!IMPORTANT]
> **You must bring your own game.** This project contains **no game files, no game code and no assets**: only the
> installer and the source code. To play, you need **your own copy of Captain Toad: Treasure Tracker 1.4.2**, as a folder
> with its `exefs` and `romfs` folders inside (the update applied). Instructions for getting game files
> are not provided.

> [!NOTE]
> Version 1.2.0 is for **Linux** (x86-64). The **Windows** version (x64) is **experimental**: it builds and starts, but it
> hasn't been tested on a Windows PC yet, so expect problems there (controllers, the DualSense's HD rumble and speaker,
> audio). Reports are welcome.

> [!NOTE]
> **Made with AI, tested by hand.** The code of this port was written by AI (Claude, through Claude Code), directed by the
> maintainer, who tests it by playing the game. Not every level has been checked, so expect some bugs: reports are
> welcome.

## What it has

- The game at 60 FPS, with a choice of up to 120 FPS (the game's own speed doesn't change)
- 16:9, 16:10, 21:9 and 32:9 screens, internal resolution, anti-aliasing and upscaling options
- Mouse and keyboard, with the pointer as the touch screen, or a controller, with gyro aiming, vibration, the
  DualSense's touchpad and adaptive triggers; the game shows the buttons of what you are playing with
- The **Special Episode DLC**, optional, from your own copy
- The game's **two-player modes**, with a controller each (or one player on the keyboard and mouse)
- An installer and a settings menu in English, Spanish, French, German, Italian, Dutch, Portuguese (Brazil), Japanese,
  Korean and Chinese

Not in this version: VR, the eShop, amiibo and mods. What comes next is in the
[roadmap](ROADMAP.md).

## Install

1. Put the AppImage in a folder of its own: by default the game is installed next to it. Make it executable and open
   it:

       chmod +x CaptainRecomp-1.2.0-linux-x86_64.AppImage
       ./CaptainRecomp-1.2.0-linux-x86_64.AppImage

2. **Your game**: choose the folder with your own copy of Captain Toad: Treasure Tracker 1.4.2 (the one that has **`exefs`**
   and **`romfs`** inside). If you have the Special Episode DLC, choose its folder too. Then press **Continue**.
3. **Confirm**: check what will be installed and where, and press **Install**. The installer copies the game data,
   recompiles the game code for your PC and prepares the shaders. This is done once and takes several minutes (about 7 on
   a recent laptop).
4. Press **Play**. From then on, opening the AppImage starts the game.

**Windows (experimental)**: extract `CaptainRecomp-1.2.0-windows.zip` to a folder of its own and open
`CaptainToadRecomp.exe`. The same installer then asks for your game and does the same steps.

The DLC can also be added later, from the menu (**Game > DLC**). The game then restarts; nothing is recompiled.

There are no automatic updates yet: to update, download the new AppImage and put it in the same folder, in the old one's
place. Your game data, saves and settings stay.

Only folders are supported: no NSP / XCI files and no mods.

## What you need

- Linux (x86-64) with glibc 2.35 or newer: Ubuntu 22.04, Debian 12, Fedora 36, Arch...
- or Windows 10 / 11 (x64), experimental
- A 64-bit CPU (AVX2 recommended; CPUs without it work, slower), a GPU with Vulkan 1.3 and an up-to-date driver
- 8 GB RAM (16 GB recommended)
- About 8 GB of free space to install, a little more with the DLC
- Your own copy of Captain Toad: Treasure Tracker 1.4.2, as a folder with `exefs` and `romfs`

It has been tested on an NVIDIA graphics card. AMD and Intel cards should work, but haven't been tested yet.

## Settings

Open the menu with **F1** or **Esc**, with **OPTIONS** on the title screen, or with a controller (Create + Options, View +
Menu or - and +, pressed together). L / R or Q / E change the category:

- **Display**: monitor, window mode, resolution, aspect ratio, frame rate, VSync
- **Graphics**: internal resolution, anti-aliasing, upscaling (AMD FSR 1 or Mitchell-Netravali), texture filtering and
  detail, shadow quality, smooth gradients
- **Performance**: latency, shaders, the FPS counter and the performance overlay
- **Audio**
- **Controls** (gyro, vibration, sticks, mouse) and **Layout** (every key and button)
- **Accessibility**: camera inversion
- **Language**: the menu's and the game's
- **Game**: the DLC, and quitting the game

## Controls

| Switch | Keyboard and mouse | Controller |
|---|---|---|
| Touch screen | left click | - |
| Camera | right-drag, or Num 8 / 4 / 5 / 6 | right stick |
| Left stick | W A S D | left stick |
| A / B / X / Y | K / J / L / I | by position (east = A, south = B) |
| L / R, ZL / ZR | Q / E, 1 / 3 | shoulder buttons / triggers |
| + / - | Enter / Backspace | Start / Back |
| D-pad | arrow keys | d-pad |

Fullscreen: F11 or Alt+Enter. Everything can be rebound in the menu (Layout). Controllers with a gyro (PlayStation,
Switch Pro, Joy-Con) give the game its motion controls.

## Files

The install folder holds:

- your game data, the game code built from it, and the DLC if you added it
- `save/` (your saves), `cache/` (compiled shaders), `settings.ini`
- the log, `CaptainToadRecomp.log`, and the last four starts' logs (`CaptainToadRecomp.1.log` is the one before)
- `reports/`: the reports made for a problem

Never share the install folder: it holds Nintendo's game.

## Reporting a problem

In the game, press **Esc** > **Game** > **Report a problem** > **Create a report**. The menu shows where the file (a `.zip`)
was saved, and **Show the report file** opens its folder. Attach that file to a
[bug report](https://github.com/CitrineEchoes/CaptainRecomp/issues/new?template=bug_report.yml): it holds what's needed
(your system, processor, memory, graphics card and driver, your settings, the game's recent logs and the shader preparation's). Nothing is sent
by the game itself. If the game closed by itself, the next start offers the same file.

## Building from source

- Linux: [docs/linux.md](docs/linux.md). The program is built in a container (`tools/linux/appimage.sh`, then
  `tools/linux/dev_quick.sh` for quick runtime-only rebuilds); the game code generator runs from `tools/venv`.
- Windows (experimental): [docs/BUILD-windows.md](docs/BUILD-windows.md).

## How it works

- `tools/`: the recompiler (Python). `gen.py` lifts every function of the game's NSO modules to C (`lifter.py`).
- `runtime/`: the program. A module loader, a small Horizon kernel, IPC services, HLE of SDK functions, NVN on Vulkan
  with a Maxwell shader translator (`runtime/nvn`), the menu (Dear ImGui), the installer (`runtime/ui/setup.mm`), the
  game code build (`runtime/gamebuild.c`) and the DLC (`runtime/dlc.c`). The Captain Toad specific hooks (mouse camera,
  touch, title menu, frame rate, aspect ratio) are in `runtime/hle/captain_toad.c` and `runtime/hle/ct_*.c`.
- Debugging switches are environment variables (`CTOAD_*`), documented where they're read.

## Credits

This port is built on **Super Odyssey PC Recomp**, the *Super Mario Odyssey* PC port by Simon3Sarkis and its
contributors (MIT license), and on what that project credits:

- **Power Moon Recomp** by its contributors (MIT license).
- **[LAS Recomp](https://github.com/peiikai/LASRecomp)** by Peiikai and its contributors: the static recompiler,
  runtime and renderer, and the frame interpolation (MIT license).
- **[Odyssey Recomp](https://github.com/rwwo8/OdysseyRecomp)** by its contributors: the approach of compiling the drawn
  shaders before the first start (MIT license).
- **[PrimeRecomp](https://github.com/gminustwo/primerecomp)** by its contributors: the GPU ASTC texture decoder
  (`runtime/nvn/vulkan/astc_gpu.c`) and its GPU scratch memory (MIT license).
- **[Savage Wind Recomp](https://github.com/Revivedx/SavageWindRecomp)** by Revivedx and its contributors: how the motion
  sensor's orientation is handed to the game (MIT license).
- **[mkw-recomp](https://github.com/adriadam10/mkw-recomp)** by Adrià: the Switch 2 controller support over Bluetooth LE
  (`runtime/switch2*.c`, `switch2*.h`; MIT license). The Pro Controller 2's motion axes follow SDL's Switch 2 driver
  (zlib).
- **SuperTreasure** by BelmanteGu (MIT license): the frame rates above 60 are based on its method (which of the game's
  functions to hold back and what to draw in between). The code (`runtime/hle/ct_fps.c`) was rewritten for this port, not
  copied as it was.
- **[RenHDrum](https://github.com/trzz1214/RenHDrum)**: the HD rumble on a DualSense (MIT or Apache 2.0).
- **[Kenney](https://www.kenney.nl)**: the button icons (Input Prompts, CC0).
- [Switchbrew](https://switchbrew.org) and [envytools](https://github.com/envytools/envytools): documentation of the
  Switch's system interfaces and the Maxwell GPU.
- An MIT-licensed open-source project's audio renderer and shader instruction decoders (`third_party/ryujinx/LICENSE.txt`).
- Libraries: [SDL 3](https://libsdl.org) (zlib), [Dear ImGui](https://github.com/ocornut/imgui) (MIT),
  [Vulkan Memory Allocator](https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator) (MIT),
  [shaderc](https://github.com/google/shaderc) (Apache 2.0), [SMAA](https://github.com/iryoku/smaa) (MIT),
  [AMD FSR 1](https://github.com/GPUOpen-Effects/FidelityFX-FSR) (MIT), the [Roboto](https://github.com/googlefonts/roboto)
  font (Apache 2.0), [FFmpeg](https://ffmpeg.org) (LGPL, linked dynamically).
- In the release, to build the game code on your PC: [Zig](https://ziglang.org) (MIT) with LLVM / Clang / LLD (Apache
  2.0 with LLVM exception) and MinGW-w64 headers; the generator runs on [Python](https://www.python.org) (PSF license)
  with [Capstone](https://www.capstone-engine.org) (BSD), [Unicorn](https://www.unicorn-engine.org) (GPL 2.0) and
  [LZ4](https://github.com/python-lz4/python-lz4) (BSD). The release carries every licence in `licenses/`.

## Legal

This is a fan project. It is not affiliated with, endorsed by or sponsored by Nintendo. *Captain Toad: Treasure
Tracker* and *Nintendo Switch* are trademarks of Nintendo. No game files, game code, assets or fonts are included in
this repository or its releases, and nothing built from your game files may be shared. You must provide your own legally
obtained copy of the game.

## License

The code of this repository is under the [MIT License](LICENSE) (it keeps the copyright notices of LAS Recomp, Power Moon
Recomp, Super Odyssey PC Recomp and SuperTreasure). The work done in this repository also carries an **attribution
condition**: whoever uses, adapts or ports any of it - by hand or with an AI tool - must credit CaptainRecomp with a link to
this repository in their README and in their credits or release notes (details in [LICENSE](LICENSE)). Third-party components keep their own licenses (above, and in `third_party/`).
The license covers this project's code only: it grants nothing for Nintendo's game.
