#!/bin/bash
# RenHDrum (github.com/trzz1214/RenHDrum, MIT OR Apache-2.0): the Switch's HD rumble on a DualSense's voice-coil
# actuators (runtime/hle/renhdrum.c loads it at run time; without it the vibration is SDL's two motors, as before).
# The author's release binaries at a pinned version, checked against their sha256 (the release's SHA256SUMS), into
# build/renhdrum/: librenhdrum.so (Linux) and renhdrum.dll (Windows). The header and the licences are in
# third_party/renhdrum/. tools/linux/dev_quick.sh and package.sh copy the library next to the program.
set -euo pipefail
cd "$(dirname "$0")/.."
. tools/fetch.sh
O=build/renhdrum
mkdir -p "$O"
R=https://github.com/trzz1214/RenHDrum/releases/download/v0.7.2
fetch_file "$R/librenhdrum.so" "$O/librenhdrum.so" fd444f1ef824ecbecb783fbab7860fad629fdfc63249afd8bfca8edea70cc5d7
fetch_file "$R/renhdrum.dll" "$O/renhdrum.dll" 07fc2ca91172016d467016a556bd40fe50c6a884dd3ac03801180534a037c63d
fetch_file "$R/renhdrum.h" "$O/renhdrum.h" 2a517ecd45aa7b239bae03f882714e79a9ce6ee9fccf0834f5130325bd4e5f1b
cmp -s "$O/renhdrum.h" third_party/renhdrum/renhdrum.h || { echo "fetch_renhdrum: the release's header differs from third_party/renhdrum/renhdrum.h"; exit 1; }
echo "RenHDrum v0.7.2 in $O"
