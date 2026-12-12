#!/bin/bash
# usage: tools/zig_slim.sh <game code flags>: the Windows release's compiler, build/zig-slim/ (shipped as zig/), made
# from tools/fetch_zig.sh's build/zig/. The full zig compiles the MinGW C runtime and its own runtime library from
# ~4000 source files on the player's machine at the first link; here they are built once, ahead of time, and only
# what building the game code reads is kept:
#   zig.exe, lib/std/std.zig (how zig finds its lib folder), the headers the game code and the generator's output
#   include (from the compiler's dependency lists of probes), rt/ = the runtime libraries a `zig cc -shared` link uses
#   and rt/link.rsp = that link's flags and libraries (runtime/gamebuild.c links with `zig lld-link
#   @rt/link.rsp -LIBPATH:rt`).
# Checked at the end: the probes compiled and linked with the slim copy and an empty cache build nothing from source.
# On Linux (tools/wincross/build.sh): ZIG_DIR=<zig for Windows, tools/fetch_zig.sh's folder> and ZIG_HOST=<the same zig
# release for Linux, its Windows libc kept>. What gets built - the runtime libraries, the header list - is the Windows
# target's, the same from either zig; the Linux one builds it with -target x86_64-windows-gnu (zig.exe can't run
# under Wine: its cache stops at "manifest_create Unexpected"). The slim zig.exe itself is not run there: the check
# at 3. is skipped (a Windows machine's first game code build is that check).
set -euo pipefail
cd "$(dirname "$0")/.."
Z=${ZIG_DIR:-build/zig} O=build/zig-slim W=build/zig-slim-work OA=$PWD/build/zig-slim
[ -x $Z/zig.exe ] || { echo "tools/fetch_zig.sh first (the compiler)"; exit 1; }
ZB=$Z ZBIN=$PWD/$Z/zig.exe TGT=()  # (the zig that builds, and its target flags)
if [ -n "${ZIG_HOST:-}" ]; then
    ZB=$ZIG_HOST ZBIN=$PWD/$ZIG_HOST/zig TGT=(-target x86_64-windows-gnu)
    cygpath() { echo "$2"; }
fi
rm -rf $O $W
mkdir -p $W/cache $O/lib/std $O/rt
export ZIG_GLOBAL_CACHE_DIR="$(cygpath -w "$PWD/$W/cache")" ZIG_LOCAL_CACHE_DIR="$(cygpath -w "$PWD/$W/cache")"
mkdir -p $W/tmp
export TMPDIR="$(cygpath -w "$PWD/$W/tmp")" TMP="$(cygpath -w "$PWD/$W/tmp")" TEMP="$(cygpath -w "$PWD/$W/tmp")"  # (MSYS's /c/... TMPDIR: not for zig)
flags=()  # (the game code's flags as gamebuild.c add_cflags passes them to zig)
for f in "$@"; do
    case $f in -march=*) c=${f#-march=}; flags+=("-mcpu=${c//-/_}") ;; *) flags+=("$f") ;; esac
done
# The runtime's flags: the game code's, but for the baseline x86-64 CPU. Every player's game code is linked with this
# one runtime, also on CPUs older than the game code's x86-64-v3 (gamelib.c: those compile the game code for what
# they have), so it must not use AVX, FMA or BMI: built for v3 it called the C library's fma, memcpy... with them, and
# a CPU without AVX stopped at Play with an illegal instruction in ctoad_game.dll (#87, Pentium Gold 4415U).
rtflags=()
for f in "${flags[@]}"; do
    case $f in -mcpu=*) rtflags+=("-mcpu=x86_64") ;; *) rtflags+=("$f") ;; esac
done

# 1. the headers: what the generated C (cpu.h, simd.h) and tools/gamelib_entry.c include, plus every system header the
# generator can write into a generated file. A code mod's <module>_sites.c carries `#include <stdint.h>` and
# `#include <stdio.h>` (gen.py Sites.file), and the slim copy had no stdio.h: a player's modded build failed with
# "'stdio.h' file not found". The list comes from the generator's sources, not from here, so a header it starts
# emitting is probed too.
gensrc=(tools/gen.py tools/lifter.py tools/simd_c.py tools/passes.py)
for f in "${gensrc[@]}"; do
    [ -f "$f" ] || { echo "tools/zig_slim.sh: $f is missing (the system headers come from it)"; exit 1; }
done
syshdrs=$(grep -hoE '#[[:space:]]*include[[:space:]]*<[^>]+>' "${gensrc[@]}" |
    sed 's/^#[[:space:]]*include[[:space:]]*<//; s/>$//' | sort -u | tr '\n' ' ' || true)
# (none since the code mods left the generator: its files include only cpu.h and simd.h; stdint.h, which cpu.h
# includes, stands in so the probe stays one)
[ -n "$syshdrs" ] || syshdrs=stdint.h
printf '#include "cpu.h"\n#include "simd.h"\n' > $W/probe.c
{ for h in $syshdrs; do printf '#include <%s>\n' "$h"; done; } > $W/hdrs.c
echo "tools/zig_slim.sh: the generator's system headers: $syshdrs"
"$ZBIN" cc "${TGT[@]}" "${flags[@]}" -Iruntime -c $W/probe.c -o $W/probe.o -MD -MF $W/probe.d
"$ZBIN" cc "${TGT[@]}" "${flags[@]}" -c $W/hdrs.c -o $W/hdrs.o -MD -MF $W/hdrs.d
"$ZBIN" cc "${TGT[@]}" "${flags[@]}" -Iruntime '-DGAMELIB_ID="0"' -c tools/gamelib_entry.c -o $W/entry.o -MD -MF $W/entry.d
n=0
for h in $(cat $W/probe.d $W/hdrs.d $W/entry.d | tr ' ' '\n' | tr -d '\r' | sed -n "s|^\(.*/\)\?$ZB/lib/|lib/|p" | sort -u); do
    mkdir -p "$O/$(dirname "$h")"
    cp "$Z/$h" "$O/$h"
    n=$((n + 1))
done
cp $Z/zig.exe $Z/LICENSE $O/
cp $Z/lib/std/std.zig $O/lib/std/

# 2. the runtime: a probe DLL importing from the exe, linked the way the full zig does it (-v: its lld-link line).
# The link gets an explicit CPU (rtflags: the baseline): zig builds its runtime (compiler_rt, the MinGW C library:
# memcpy, fma, ...) for the link's CPU, and without -mcpu that is this machine's - 0.1.0 / 0.1.1 shipped one with
# AVX-512 (crash on most Intel CPUs and AMD before Zen 4: illegal instruction in ctoad_game.dll); with the game
# code's x86-64-v3 it crashed on CPUs without AVX2 / FMA (#87).
printf 'LIBRARY CaptainToadRecomp.exe\nEXPORTS\nprobe_host\n' > $W/host.def
printf 'void probe_host(void);\n__declspec(dllexport) void probe(void) { probe_host(); }\n' > $W/dll.c
(cd $W && "$ZBIN" dlltool -d host.def -l host.a -m i386:x86-64 && "$ZBIN" cc "${TGT[@]}" "${rtflags[@]}" -c dll.c -o dll.o &&
    "$ZBIN" cc "${TGT[@]}" "${rtflags[@]}" -shared -o probe.dll dll.o host.a -v 2> link.log) || { echo "tools/zig_slim.sh: probe link failed ($W/link.log)"; exit 1; }
line=$(grep '^lld-link ' $W/link.log | tail -1 | tr -d '\r')
[ -n "$line" ] || { echo "tools/zig_slim.sh: no lld-link line in $W/link.log"; exit 1; }
: > $O/rt/link.rsp
for t in $line; do
    case $t in
        lld-link) ;;
        -OUT:*|-PDB:*|-PDBALTPATH:*|-DEBUG|-IMPLIB:*) ;;  # (gamebuild.c: -OUT; no debug info, no import library)
        -*) echo "$t" >> $O/rt/link.rsp ;;
        *ubsan_rt*) ;;  # (the sanitizer runtime of an unoptimized link: the game code is built with -O1)
        *.lib|*.obj)
            if [[ $t == *cache* ]]; then  # (paths relative to the folder the probe linked in)
                p=$(cygpath -u "$t"); [[ $p == /* ]] || p=$W/$p
                cp "$p" $O/rt/
                basename "$p" >> $O/rt/link.rsp
            fi ;;
    esac
done
echo "-NOIMPLIB" >> $O/rt/link.rsp

# 3. check: the probes again with the slim copy and an empty cache (the generator's system headers too: a header a
# generated file includes but the slim zig lacks must fail here, in CI, not on a player's machine)
if [ -n "${ZIG_HOST:-}" ]; then
    echo "tools/zig_slim.sh: (Linux) the slim zig.exe's own build of the probes is not checked here"
else
rm -rf $W/cache2
export ZIG_GLOBAL_CACHE_DIR="$(cygpath -w "$PWD/$W/cache2")" ZIG_LOCAL_CACHE_DIR="$(cygpath -w "$PWD/$W/cache2")"
$O/zig.exe cc "${flags[@]}" -Iruntime -c $W/probe.c -o $W/probe2.o
$O/zig.exe cc "${flags[@]}" -c $W/hdrs.c -o $W/hdrs2.o
$O/zig.exe cc "${flags[@]}" -Iruntime '-DGAMELIB_ID="0"' -c tools/gamelib_entry.c -o $W/entry2.o
(cd $W && "$OA/zig.exe" lld-link "@$(cygpath -w "$OA/rt/link.rsp")" "-LIBPATH:$(cygpath -w "$OA/rt")" \
    -OUT:probe2.dll dll.o host.a) || { echo "tools/zig_slim.sh: the slim zig's link failed"; exit 1; }
built=$(find $W/cache2 -name '*.lib' | wc -l)
[ "$built" = 0 ] || { echo "tools/zig_slim.sh: the slim zig still built $built libraries"; exit 1; }
fi
# 4. check: no instruction beyond the baseline x86-64 in what every player's game code is linked with, whatever CPU
# it was compiled for (no AVX / AVX-512 / FMA: VEX and EVEX mnemonics start with v; no BMI, LZCNT, POPCNT). TZCNT
# is allowed: it is REP BSF, which an older CPU runs as BSF, and the compiler emits it for the baseline only where the
# input can't be zero (the two agree then).
wide=$(objdump -d $O/rt/*.lib $O/rt/*.obj 2>/dev/null | awk -F'\t' 'NF >= 3 { split($3, w, " "); print w[1] }' |
    grep -E '^(v[a-z0-9]+|andn|bextr|blsi|blsmsk|blsr|bzhi|mulx|pdep|pext|rorx|sarx|shlx|shrx|lzcnt|popcnt)$' |
    grep -vE '^(verr|verw)$' | sort | uniq -c | sort -rn || true)
[ -z "$wide" ] || { echo "tools/zig_slim.sh: the runtime has instructions beyond the baseline x86-64:"; echo "$wide" | head; exit 1; }
echo "build/zig-slim: $n headers, $(ls $O/rt | wc -l) runtime files, $(find $O -type f | wc -l) files, $(du -sh $O | cut -f1)"
