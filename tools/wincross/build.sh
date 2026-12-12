#!/bin/bash
# usage: tools/wincross/build.sh: the Windows release zip (make dist: build/dist/CaptainRecomp-<version>-windows.zip),
# built on Linux - the same package as the Windows CI (.github/workflows/build.yml), without a Windows machine:
#   - the compiler: the AppImage's build container (tools/linux/Containerfile: clang 21, lld, LLVM's binutils), with
#     clang's MinGW target and a sysroot of MSYS2 UCRT64's packages - the CI's (tools/wincross/sysroot.py, pinned in
#     tools/wincross/packages.lock);
#   - the LGPL FFmpeg (make deps-windows) cross-compiled the same way;
#   - zig for Windows, its runtime built ahead of time for Windows (tools/zig_slim.sh) by the same zig release for
#     Linux;
#   - the game code generator: the Python Software Foundation's Python 3.12 for Windows (its NuGet package, the same
#     signed files as python.org's) with the Windows wheels of capstone, unicorn and lz4, packed by tools/pyembed.py.
# Everything is pinned by sha256. The builds run in containers with the repository at /src, so no path of this
# machine ends up in the files (tools/dist_check_paths.sh checks).
# Needs: podman, the build container (tools/linux/appimage.sh x86_64 once).
# Not checked here (the CI's real Windows machine does): the Windows-only runtime tests (make test-win-native), the
# upscaler DLLs' signatures (their pinned hashes are), and the slim zig.exe's own build (tools/zig_slim.sh step 3).
set -euo pipefail
cd "$(dirname "$0")/../.."
R=$PWD
IMG=localhost/captaintoadrecomp-build:amd64
SYS=/src/build/wincross/ucrt64
. tools/fetch.sh

podman image exists "$IMG" || { echo "no build container yet: run tools/linux/appimage.sh x86_64 once"; exit 1; }

# the build container: the repository at /src, LLVM's tools first (dlltool: FFmpeg's configure looks for that name)
mkdir -p build/wincross/bin
ln -sfn /usr/lib/llvm-21/bin/llvm-dlltool build/wincross/bin/dlltool
in_build() {
    podman run --rm --security-opt label=disable --arch amd64 -v "$R:/src" -w /src \
        -e PATH=/src/build/wincross/bin:/usr/lib/llvm-21/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
        -e WINCROSS="--target=x86_64-w64-mingw32 --sysroot=$SYS" -e WINCROSS_SYSROOT=$SYS -e USERNAME="$(id -un)" \
        "$IMG" "$@"
}
MAKEVARS=(PLATFORM=windows WINCROSS=1 WINCROSS_SYSROOT=$SYS
    "CROSS=--target=x86_64-w64-mingw32 --sysroot=$SYS -I/src/tools/wincross/include -pthread"
    "WINDRES=llvm-windres --target=x86_64-w64-mingw32 -I$SYS/include" STRIP=llvm-strip OBJDUMP=llvm-objdump
    GEN_VPY=python3 ZIG_DIR=build/wincross/zig)

echo "== 1/5 sysroot (MSYS2 UCRT64 packages)"
python3 tools/wincross/sysroot.py

echo "== 2/5 LGPL FFmpeg"
in_build tools/build_deps_windows.sh

echo "== 3/5 zig for Windows, its runtime built ahead of time; the upscaler runtimes"
GENFLAGS=$(in_build make -s "${MAKEVARS[@]}" print-genflags)
in_build bash -c "ZIG_TARGET=x86_64-windows ZIG_DIR=build/wincross/zig tools/fetch_zig.sh &&
    ZIG_TARGET=x86_64-linux ZIG_LIBC_OS=windows ZIG_DIR=build/wincross/zig-linux tools/fetch_zig.sh &&
    ZIG_DIR=build/wincross/zig ZIG_HOST=build/wincross/zig-linux tools/zig_slim.sh $GENFLAGS && bash tools/fetch_upscalers.sh && bash tools/fetch_renhdrum.sh"

echo "== 4/5 the game code generator (Python 3.12 for Windows)"
P=build/wincross/python
mkdir -p $P/dl
fetch_file https://www.nuget.org/api/v2/package/python/3.12.10 $P/dl/python.3.12.10.nupkg \
    0eb85c2dfccccf1b17352de4c397f69194035b7d37149eacc16f1147d93de3b8
W=https://files.pythonhosted.org/packages
fetch_file $W/50/e6/6f06fdb6a9ed32b2f7cd9c036b92d5324112c3ef7080f2c71efc367d40dd/capstone-5.0.9-py3-none-win_amd64.whl \
    $P/dl/capstone-5.0.9-py3-none-win_amd64.whl 732cedbbb56d42e723f14d7af6387f1454194a820b4b96b56d1e53f865ef85d0
fetch_file $W/70/3d/de7be9bd1addabe6d8a1369381f8a080400c349850e978689c5e18287957/unicorn-2.1.4-cp37-abi3-win_amd64.whl \
    $P/dl/unicorn-2.1.4-cp37-abi3-win_amd64.whl d7107500c64ce5c168fbff6bef9485b5db1350050036f4cea568650cf8bdbdf5
fetch_file $W/a5/0b/a54cd7406995ab097fceb907c7eb13a6ddd49e0b231e448f1a81a50af65c/lz4-4.4.5-cp312-cp312-win_amd64.whl \
    $P/dl/lz4-4.4.5-cp312-cp312-win_amd64.whl 713a777de88a73425cf08eb11f742cd2c98628e79a8673d6a52e3c5f0c116f33
rm -rf $P/home $P/site $P/nupkg
python3 -m zipfile -e $P/dl/python.3.12.10.nupkg $P/nupkg
mv $P/nupkg/tools $P/home && rm -rf $P/nupkg
for w in $P/dl/*.whl; do python3 -m zipfile -e "$w" $P/site; done  # (a wheel: the packages at its root)
in_build env PYEMBED_HOME=$P/home PYEMBED_SITE=$P/site PYEMBED_VERSION=3.12 python3 tools/pyembed.py build/helper/ctoadgen

echo "== 5/5 the program and the package (make dist)"
in_build env PYEMBED_HOME=$P/home PYEMBED_SITE=$P/site make -j"$(nproc)" "${MAKEVARS[@]}" dist
ls -la build/dist/*.zip
