#!/bin/bash
# RenHDrum (github.com/trzz1214/RenHDrum, MIT OR Apache-2.0): the Switch's HD rumble on a DualSense's voice-coil
# actuators (runtime/hle/renhdrum.c loads it at run time; without it the vibration is SDL's two motors, as before).
# The author's release binaries at a pinned version, checked against their sha256 (the release's SHA256SUMS), into
# build/renhdrum/: librenhdrum.so (Linux; the release calls it librenhdrum-linux-x64.so) and renhdrum.dll (Windows). The header and the licences are in
# third_party/renhdrum/. tools/linux/dev_quick.sh and package.sh copy the library next to the program.
set -euo pipefail
cd "$(dirname "$0")/.."
. tools/fetch.sh
O=build/renhdrum
mkdir -p "$O"
R=https://github.com/trzz1214/RenHDrum/releases/download/v0.8.0
fetch_file "$R/librenhdrum-linux-x64.so" "$O/librenhdrum.so" 2806b99e308a6124488f89142e9e865ccd864ebac07cbcf4ed354a3e61debc5a
fetch_file "$R/renhdrum.dll" "$O/renhdrum.dll" cbacf4eae2527bda6835b155c5d03da519723dfef4aa0b61d61ac796645c7338
fetch_file "$R/renhdrum.h" "$O/renhdrum.h" 21d737f7de0c866d34e2698e2a47d49985728a0d068ec5c10f9ed60f03f38925
cmp -s "$O/renhdrum.h" third_party/renhdrum/renhdrum.h || { echo "fetch_renhdrum: the release's header differs from third_party/renhdrum/renhdrum.h"; exit 1; }
echo "RenHDrum v0.8.0 in $O"
