#!/bin/bash
# usage: tools/wincross/dlls.sh <exe> <dll folder>...: the DLLs from those folders that <exe> loads, directly or through
# each other, one path per line (make dist on Linux: what ldd lists on Windows). vulkan-1.dll is left out: the
# system's (the GPU driver installs it).
set -euo pipefail
OBJDUMP=${OBJDUMP:-llvm-objdump}
exe=$1; shift
seen=" " todo=("$exe")
while [ ${#todo[@]} -gt 0 ]; do
    f=${todo[0]}; todo=("${todo[@]:1}")
    for d in $("$OBJDUMP" -p "$f" | awk '/DLL Name/ {print $3}'); do
        [ "${d,,}" = vulkan-1.dll ] && continue
        for dir in "$@"; do
            p=$(find "$dir" -maxdepth 1 -iname "$d" | head -1)
            [ -n "$p" ] || continue
            case "$seen" in *" $p "*) ;; *) seen="$seen$p "; todo+=("$p"); echo "$p" ;; esac
            break
        done
    done
done
