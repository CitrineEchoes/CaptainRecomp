#!/bin/bash
# The vendors' upscaler runtimes the Windows release ships next to the exe (each loaded only when chosen in the menu),
# fetched from the vendors' own repositories at pinned revisions into build/upscalers/, each checked against its
# sha256 and its Authenticode signature (the vendor's), with the licence it comes under:
# - NVIDIA DLSS 310.9.1: nvngx_dlss.dll - github.com/NVIDIA/DLSS (NVIDIA RTX SDKs licence)
# - AMD FidelityFX SDK 2.4.0 (FSR 3.1 / FSR 4, FSR frame generation): amd_fidelityfx_loader_vk.dll,
#   amd_fidelityfx_upscaler_vk.dll, amd_fidelityfx_framegeneration_vk.dll -
#   github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK
# - Intel XeSS 2.0.2: libxess.dll - github.com/intel/xess
# make dist copies them (and the licences: tools/dist_licenses.sh). Skipped for a file already there with its hash.
set -euo pipefail
cd "$(dirname "$0")/.."
. tools/fetch.sh
O=build/upscalers
mkdir -p "$O"

DLSS=https://github.com/NVIDIA/DLSS/raw/v310.9.1
AMD=https://raw.githubusercontent.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/7539ae8b6568ad29ed78a753404351daf3b5cca7/Kits/FidelityFX/signedbin
XESS=https://raw.githubusercontent.com/intel/xess/de0fb9c1c510661c571164e1418ceca8101dab69

signer() {  # file [expected signer] -> the subject of its valid Authenticode signature, or nothing
    # (Linux - tools/wincross/build.sh - has no Windows signature check: there the pinned sha256 alone, the hashes of
    # the files this check passed on Windows)
    if ! command -v powershell.exe >/dev/null 2>&1; then echo "${2:-}"; return; fi
    powershell.exe -NoProfile -Command "\$s = Get-AuthenticodeSignature -LiteralPath '$(cygpath -w "$1")'; if (\$s.Status -eq 'Valid') { \$s.SignerCertificate.Subject }" | tr -d '\r'
}

get() {  # url sha256 file signer-pattern (empty: a text file, no signature)
    local f="$O/$3"
    fetch_file "$1" "$f" "$2" || exit 1
    if [ -n "$4" ]; then
        local s; s=$(signer "$f" "$4")
        [[ "$s" == *"$4"* ]] || { echo "$3: not signed by $4 (signature: ${s:-none})"; exit 1; }
    fi
}

get "$DLSS/lib/Windows_x86_64/rel/nvngx_dlss.dll" 3975567b8943c53acce397f2b72380092f84f162d00b0d2c7d08a1025c563983 \
    nvngx_dlss.dll "NVIDIA Corporation"
get "$DLSS/LICENSE.txt" "$(fetch_sha256 third_party/dlss/LICENSE.txt)" NVIDIA-RTX-SDK-LICENSE.txt ""
get "$AMD/amd_fidelityfx_loader_vk.dll" 38a56a01fb3565c0757d9f5c1e4e69de4b65e5f2e5769b323b200dc1f142bab9 \
    amd_fidelityfx_loader_vk.dll "Advanced Micro Devices"
get "$AMD/amd_fidelityfx_upscaler_vk.dll" 4a7e895af6e0b615d40a84d59eb8c2b1054ad91cdd0c739567940270d51bdab7 \
    amd_fidelityfx_upscaler_vk.dll "Advanced Micro Devices"
get "$AMD/amd_fidelityfx_framegeneration_vk.dll" d002dabff8c5e71eaa715fc99438cd4dc81230262a7897b16bc402efec3498b4     amd_fidelityfx_framegeneration_vk.dll "Advanced Micro Devices"
get "$XESS/bin/libxess.dll" 251659dd84a3e84de67c886a4186e01f3eca49b00641906fe38bb6b807e5d5b7 libxess.dll "Intel Corporation"
# NVIDIA Streamline 2.14.16 (DLSS frame generation, Reflex: runtime/nvn/vulkan/sl_glue.cpp): its runtime DLLs from the
# SDK release zip (pinned), each checked for NVIDIA's signature.
SL_DLLS="sl.interposer.dll sl.common.dll sl.dlss_g.dll sl.reflex.dll sl.pcl.dll nvngx_dlssg.dll NvLowLatencyVk.dll"
need=0
for f in $SL_DLLS; do [ -f "$O/$f" ] || need=1; done
if [ $need = 1 ]; then
    Z="$O/streamline-sdk.zip"
    fetch_file https://github.com/NVIDIAGameWorks/Streamline/releases/download/v2.14.16/streamline-sdk-v2.14.16.zip \
        "$Z" 32041e51db0cab709a271b72a352281b690c2abbd669a827809401a5dd23956b
    for f in $SL_DLLS nvngx_dlss.license.txt reflex.license.txt; do  # (Python where there's no unzip: the build container)
        if command -v unzip >/dev/null; then unzip -o -j -q "$Z" "bin/x64/$f" -d "$O"
        else python3 -c 'import sys, zipfile; open(sys.argv[3], "wb").write(zipfile.ZipFile(sys.argv[1]).read(sys.argv[2]))' "$Z" "bin/x64/$f" "$O/$f"; fi
    done
    rm -f "$Z"
fi
for f in $SL_DLLS; do
    s=$(signer "$O/$f" "NVIDIA Corporation")
    [[ "$s" == *"NVIDIA Corporation"* ]] || { echo "$f: not signed by NVIDIA (signature: ${s:-none})"; exit 1; }
done
echo "upscalers: $(ls "$O" | tr '\n' ' ')"
