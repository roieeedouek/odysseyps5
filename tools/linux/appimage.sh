#!/bin/bash
# make appimage ARCH=<x86_64|aarch64>: build/dist/Super Odyssey PC Recomp-<version>-linux-<arch>.AppImage, built in Ubuntu 22.04
# containers (podman; tools/linux/Containerfile) so it runs on glibc 2.35+ distributions. Everything is built inside
# the amd64 container - aarch64 cross-compiled against the arm64 image's root filesystem (build/linux/aarch64/sysroot)
# - except the generator helpers, which PyInstaller freezes in a container of their own arch (arm64: QEMU, binfmt).
# No game code inside: the setup page builds it on the player's machine. See docs/linux.md.
set -euo pipefail
cd "$(dirname "$0")/../.."
ARCH=${1:?usage: tools/linux/appimage.sh x86_64|aarch64}
case $ARCH in x86_64) PODARCH=amd64 ;; aarch64) PODARCH=arm64 ;;
    *) echo "unknown arch $ARCH"; exit 1 ;; esac

image() {  # arch -> tag (built once per Containerfile, then cached by podman)
    local arch=$1 sum tag legacy out
    legacy="localhost/superodysseyrecomp-build:$arch"
    # Tag by content: a changed Containerfile builds a new image, an unchanged one is reused (also when CI has
    # restored it from its cache).
    sum=$(sha256sum tools/linux/Containerfile) || return 1
    tag="localhost/superodysseyrecomp-build:$arch-${sum:0:12}"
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
    podman run --rm --arch "$arch" -v "$PWD:/src" -w /src -e SYSROOT=/src/build/linux/aarch64/sysroot "$img" "$@"
}

HOST_ARCH=$(uname -m)
if [ "$ARCH" = "$HOST_ARCH" ]; then
    # Native build (x86_64 on amd64, or aarch64 on ubuntu-24.04-arm): single container, no cross-compile or QEMU.
    NATIVE=$(image "$PODARCH") || exit 1
    run "$NATIVE" tools/linux/gen_helper.sh "$ARCH"
    run "$NATIVE" tools/linux/package.sh "$ARCH"
elif [ "$ARCH" = aarch64 ]; then
    AMD=$(image amd64) || exit 1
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
    run "$AMD" tools/linux/package.sh "$ARCH"
else
    echo "cross-building $ARCH on $HOST_ARCH is not supported" >&2
    exit 1
fi
