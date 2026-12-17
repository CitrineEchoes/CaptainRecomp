# Building CaptainRecomp on Windows (x86-64)

> [!NOTE]
> The Windows version is **experimental** in 1.2.0: the release zip builds (also from Linux, below) and the game installs
> and starts under Proton, but it hasn't been tested on a Windows PC yet. Not checked there: controllers, the DualSense's
> HD rumble and speaker (RenHDrum, over USB and Bluetooth), audio, HDR and the shader preparation.

## One-time setup
Run in PowerShell from the repo root:

    powershell -ExecutionPolicy Bypass -File tools\setup_windows.ps1

This installs MSYS2 (UCRT64: clang, lld, make, SDL3, FFmpeg, Vulkan loader + headers, shaderc, Vulkan Memory
Allocator, validation layers), Python 3.12 for the tools (`tools\venv`: unicorn, capstone, lz4) and switches the clone
to LF line endings.

## Build
From an MSYS2 UCRT64 shell, or Git Bash with MSYS2 first on PATH:

    export PATH="/c/msys64/ucrt64/bin:/c/msys64/usr/bin:$PATH"
    make gen        # once (and after changes to tools/): recompile the game from extracted/exefs into generated/
    make -j16       # -> build/CaptainToadRecomp.exe and the game code library build/ctoad_game.dll
    make dlls       # the MSYS2 DLLs next to the exe (starts from Explorer / a shortcut without MSYS2 on PATH)

`make runtime-objs` compiles the runtime only (quick check). `CONSOLE=1 make` links the exe with a console window
(otherwise its output goes to `build/CaptainToadRecomp.log` when no console or redirect is attached).

## The release zip from Linux (cross build)
`tools/wincross/build.sh` makes the same `build/dist/CaptainRecomp-<version>-windows.zip` as `make dist` on Windows,
on a Linux PC with podman, in the AppImage's build container (run `tools/linux/appimage.sh x86_64` once first):
clang's MinGW target with a sysroot of the CI's MSYS2 UCRT64 packages (`tools/wincross/sysroot.py`, pinned in
`tools/wincross/packages.lock`; `--update` takes newer ones), the LGPL FFmpeg cross-compiled, zig for Windows with its
runtime built ahead of time by the same zig for Linux, and the Python Software Foundation's Python 3.12 for Windows for
the generator. Not checked there (the CI's Windows machine does): `make test-win-native`, the upscaler DLLs'
signatures (their pinned hashes are), and the slim zig.exe's own probe build. Test the zip on a Windows PC.

## Notes
- Guest window 0x70_0000_0000..0x73_2000_0000 is reserved with VirtualAlloc and committed per region (kernel
  regions, modules, HLE heap); stray first touches are committed by a vectored exception handler.
- AArch64 FP/SIMD instructions are lowered to C (`gen.py --simd=c`, the default on non-arm64 hosts).
- Renderer: Vulkan (runtime/nvn/vulkan); shaders are translated to GLSL and compiled with shaderc
  (runtime/nvn/maxwell/translate.c).
- If the guest window is taken at startup, the program re-executes itself once for a fresh address layout; the first
  process waits for it and passes its exit code on.

## Tests
- `tools/test_translate.sh`: shader translator fuzz (MSL output unchanged, GLSL compiles and validates).
- `tools/test_vk_pipelines.sh`: fuzzed shaders through the backend's compile/reflection into real pipelines.
- `tools/ctoad_run.sh`: build, boot into the game on a copy of a save (`build/testsave`), show the log.
- `CTOAD_VK_VALIDATION=1` with `VK_ADD_LAYER_PATH` pointing at `C:\msys64\ucrt64\bin`: Khronos validation layer.
