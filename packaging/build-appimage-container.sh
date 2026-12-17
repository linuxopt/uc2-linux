#!/usr/bin/env bash
# Builds out/UC2-Native-x86_64.AppImage inside an Ubuntu 22.04 container
# (packaging/container/Containerfile), so it runs on Ubuntu 22.04, Debian 12,
# Fedora 36 and every newer distro: nothing in it needs more than glibc 2.35
# or GLIBCXX_3.4.30, and check-glibc.sh fails the build otherwise.
#
#   packaging/build-appimage-container.sh [--rebuild-image]
#
# Needs podman (rootless is fine). The image is built once (about 2 GB of
# downloads: Ubuntu packages, clang 18, Rust, Qt 6.8, SDL 3, shaderc sources)
# and rebuilt when the Containerfile changes. Container builds keep their own
# cache in $UC2_BUILD_DIR/container, apart from builds on this machine.
#
# The AppImage carries its own clang + lld (packaging/build-toolchain.sh builds
# them from the LLVM source; about 20 minutes the first time, then cached).
# UC2_NO_TOOLCHAIN=1 leaves them out, for quick builds that don't need them.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(dirname "$here")
root=${UC2_BUILD_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/uc2-native-build}
image=uc2-appimage-build:jammy
command -v podman >/dev/null || { echo "error: podman not found (install podman)" >&2; exit 1; }

# The image, tagged with the Containerfile's hash. Its build context is a
# copy of the Containerfile alone: podman cannot overlay some source paths
# (this repository's has spaces, commas and parentheses).
sum=$(sha256sum "$here/container/Containerfile" | cut -c1-16)
have=$(podman image inspect --format '{{index .Labels "uc2.containerfile"}}' "$image" 2>/dev/null || true)
if [ "${1:-}" = "--rebuild-image" ] || [ "$have" != "$sum" ]; then
    ctx="$root/container-ctx"
    rm -rf "$ctx" && mkdir -p "$ctx"
    cp "$here/container/Containerfile" "$ctx/"
    echo ">> building the build image $image (once; it downloads its toolchain)"
    podman build --label "uc2.containerfile=$sum" -t "$image" "$ctx"
fi

build="$root/container"
mkdir -p "$build/home"
# The repository at /src, the build cache at /build; files stay the user's
# (keep-id). The AppImage lands in out/ as usual.
podman run --rm --userns=keep-id \
    -v "$repo:/src" -v "$build:/build" -w /src \
    -e HOME=/build/home -e UC2_BUILD_DIR=/build \
    -e CARGO_HOME=/build/cargo-home -e CARGO_TARGET_DIR=/build/cargo-target \
    -e UC2_MAX_GLIBC=2.35 -e UC2_MAX_GLIBCXX=3.4.30 ${UC2_NO_TOOLCHAIN:+-e UC2_NO_TOOLCHAIN=1} \
    "$image" bash packaging/build-appimage.sh
