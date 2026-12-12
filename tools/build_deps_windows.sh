#!/bin/bash
# make deps-windows (MSYS2 UCRT64 shell): what the shipped Windows build links against instead of MSYS2's packages,
# built from pinned sources into build/deps-win. MSYS2's FFmpeg is a GPLv3 build (x264, x265, xvid, ...); the
# release uses an LGPL-only FFmpeg with just what the game's movies need - Odyssey's are MP4 (H.264 + AAC), plus
# VP9 / VP8 / Vorbis / Opus in WebM or MP4 - and swscale.
# SDL3 (zlib licence) and the compiler runtime DLLs still come from MSYS2.
# Needs: the packages from tools/setup_windows.ps1 (clang, make, nasm). Skipped when its output exists
# (delete build/deps-win to redo).
set -euo pipefail
cd "$(dirname "$0")/.."
. tools/fetch.sh
P=$PWD/build/deps-win
S=$P/src
mkdir -p "$S"
JOBS=$(nproc)

fetch() {  # url sha256 file
    fetch_file "$1" "$S/$3" "$2"
}
unpack() { rm -rf "$S/$2" && mkdir -p "$S/$2" && tar -xf "$S/$1" -C "$S/$2" --strip-components 1 --no-same-owner; }

fetch https://ffmpeg.org/releases/ffmpeg-9.0.2.tar.xz \
      8c3850283eb25fa026482078a04051e0be17347b09ef81a0849bec15a96e002e ffmpeg-9.0.2.tar.xz

if [ ! -f "$P/lib/libavcodec.dll.a" ]; then
    unpack ffmpeg-9.0.2.tar.xz ffmpeg
    # --cc / --cxx take a command line (FFmpeg's configure runs $cc as words), so the driver mode is said here too:
    # MSYS2's clang.exe can come up as clang++.exe - one hard-linked file - and clang then runs in C++ mode ("invalid
    # argument '-std=c11' not allowed with 'C++'"). Same reason as the Makefile's CLANG.
    # WINCROSS="<clang flags>" and WINCROSS_SYSROOT (tools/wincross/build.sh, on Linux): the same build with clang's
    # MinGW target and the MSYS2 UCRT64 sysroot, LLVM's binutils (llvm-windres takes the headers' folder, not --sysroot).
    cross=()
    [ -n "${WINCROSS:-}" ] && cross=(--enable-cross-compile --cc="clang $WINCROSS" --cxx="clang++ $WINCROSS" --nm=llvm-nm
        --ar=llvm-ar --ranlib=llvm-ranlib --strip=llvm-strip --windres="llvm-windres --target=x86_64-w64-mingw32 -I${WINCROSS_SYSROOT:?}/include" --ld="clang $WINCROSS -fuse-ld=lld"
        --pkg-config=false)
    (cd "$S/ffmpeg" && ./configure --prefix="$P" --cc='clang --driver-mode=gcc' --cxx='clang++ --driver-mode=g++' --arch=x86_64 --target-os=mingw32 \
        "${cross[@]}" \
        --enable-shared --disable-static \
        --disable-autodetect --disable-programs --disable-doc --disable-network --disable-avdevice --disable-avfilter \
        --disable-swresample --disable-everything \
        --enable-protocol=file --enable-demuxer=matroska,mov \
        --enable-decoder=vp9,vp8,vorbis,opus,h264,aac --enable-parser=vp9,vp8,vorbis,opus,h264,aac \
        && make -j"$JOBS" && make install)
fi
grep -q 'GPL version 3\|--enable-gpl' "$P/lib/pkgconfig/libavcodec.pc" && { echo "deps-win: FFmpeg is not LGPL"; exit 1; }
echo "deps-win: $(ls "$P/bin"/*.dll | xargs -n1 basename | tr '\n' ' ')"
