#!/bin/bash
# make appimage ARCH=<x86_64|aarch64>: build/dist/CaptainRecomp-<version>-linux-<arch>.AppImage, built in Ubuntu 22.04
# containers (podman; tools/linux/Containerfile) so it runs on glibc 2.35+ distributions. Everything is built inside
# the amd64 container - aarch64 cross-compiled against the arm64 image's root filesystem (build/linux/aarch64/sysroot)
# - except the generator helpers, which PyInstaller freezes in a container of their own arch (arm64: QEMU, binfmt).
# No game code inside: the setup page builds it on the player's machine. See docs/linux.md.
set -euo pipefail
# PODMAN_RUN_OPTS: extra `podman run` options, e.g. --security-opt label=disable where SELinux (Fedora and its atomic
# variants) keeps the container from reading a checkout in the home folder.
cd "$(dirname "$0")/../.."
ARCH=${1:?usage: tools/linux/appimage.sh x86_64|aarch64}
case $ARCH in x86_64) PODARCH=amd64 ;; aarch64) PODARCH=arm64 ;;
    *) echo "unknown arch $ARCH"; exit 1 ;; esac

image() {  # arch -> tag (built once per Containerfile, then cached by podman)
    local arch=$1 sum tag legacy out
    legacy="localhost/captaintoadrecomp-build:$arch"
    # Tag by content: a changed Containerfile builds a new image, an unchanged one is reused (also when CI has
    # restored it from its cache).
    sum=$(sha256sum tools/linux/Containerfile) || return 1
    tag="localhost/captaintoadrecomp-build:$arch-${sum:0:12}"
    if ! podman image exists "$tag"; then
        # (the output is kept for a failure: podman's own message is what says why, e.g. unreachable package servers)
        if ! out=$(podman build -q --arch "$arch" -t "$tag" -t "$legacy" -f tools/linux/Containerfile tools/linux 2>&1); then
            printf '%s\n' "$out" >&2
            echo "image: the build container (tools/linux/Containerfile) didn't build - see above" >&2
            return 1
        fi
    fi
    # tools/linux/dev_quick.sh still names the image by arch only.
    podman tag "$tag" "$legacy" >/dev/null || { echo "image: could not tag $tag as $legacy" >&2; return 1; }
    echo "$tag"
}
run() {  # image, command...: the checkout mounted at /src
    local img=$1 arch; shift
    arch=${img##*:}; arch=${arch%%-*}  # (the hashed tag is <arch>-<sha>; the old tag is just <arch>)
    podman run --rm ${PODMAN_RUN_OPTS:-} --arch "$arch" -v "$PWD:/src" -w /src -e SYSROOT=/src/build/linux/aarch64/sysroot "$img" "$@"
}

AMD=$(image amd64) || exit 1
if [ "$ARCH" = aarch64 ]; then
    ARM=$(image arm64) || exit 1
    S=build/linux/aarch64/sysroot
    if [ ! -f "$S/.ok" ]; then  # the arm64 image's files: headers and libraries to cross-compile against
        rm -rf "$S" && mkdir -p "$S"
        c=$(podman create --arch arm64 "$ARM")
        # (anchored: only the top-level pseudo filesystems, not e.g. usr/include/<triple>/sys)
        podman export "$c" | tar -x -C "$S" --anchored --exclude='dev/*' --exclude='proc/*' --exclude='sys/*' 2>/dev/null || true
        podman rm -f "$c" >/dev/null
        # absolute symlinks (libm.so -> /lib/aarch64-linux-gnu/libm.so.6) would point into this machine's root:
        # relative, so they stay inside the sysroot
        find "$S" -type l -lname '/*' | while read -r l; do
            ln -sfn "$(realpath -m --relative-to="$(dirname "$l")" "$S$(readlink "$l")")" "$l"
        done
        touch "$S/.ok"
    fi
    run "$ARM" tools/linux/gen_helper.sh aarch64
else
    run "$AMD" tools/linux/gen_helper.sh x86_64
fi
run "$AMD" tools/linux/package.sh "$ARCH"
