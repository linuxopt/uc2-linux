#!/usr/bin/env bash
# Builds the game with the AppImage's bundled toolchain on a system that has
# no C compiler and no C library development files, like SteamOS:
#
#   packaging/test-appimage-toolchain.sh APPIMAGE ISO [IMAGE]
#
# IMAGE is a container image: docker.io/library/archlinux:latest (the default,
# the closest to SteamOS) or docker.io/library/ubuntu:22.04. In it the script
# installs only what runs a Qt program (no compiler), deletes the system's
# headers and C runtime objects (Arch's glibc package ships them), checks that
# no compiler is left, and runs the launcher's own build headless
# (UC2_LAUNCHER_BUILD_ISO, offscreen): lift, compile, link. Then uc2-run
# --info loads the result, and its imports are listed. The disc image is
# mounted read-only; nothing from it is kept outside a temporary folder.
# UC2_KEEP_GAME_LIB=FILE copies the built library out (for trying it on the
# host).
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
[ $# -ge 2 ] && [ $# -le 3 ] || { echo "usage: $0 APPIMAGE ISO [IMAGE]" >&2; exit 2; }
appimage=$(readlink -f -- "$1")
iso=$(readlink -f -- "$2")
image=${3:-docker.io/library/archlinux:latest}
[ -f "$appimage" ] || { echo "no AppImage at $appimage" >&2; exit 2; }
[ -f "$iso" ] || { echo "no disc image at $iso" >&2; exit 2; }
command -v podman >/dev/null || { echo "error: podman not found" >&2; exit 1; }

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cp -- "$appimage" "$work/app.AppImage"

podman run --rm -v "$work:/t" -v "$iso:/game.iso:ro" -e IMAGE="$image" "$image" bash -euo pipefail -c '
case "$IMAGE" in
*archlinux*)
    pacman -Sy --noconfirm --needed qt6-base libglvnd fontconfig >/dev/null
    # The image has binutils (ld, as); SteamOS does not.
    pacman -Rdd --noconfirm binutils >/dev/null 2>&1 || rm -f /usr/bin/ld /usr/bin/ld.* /usr/bin/as
    rm -rf /usr/include /usr/lib/crt1.o /usr/lib/crti.o /usr/lib/crtn.o /usr/lib/Scrt1.o /usr/lib/libc.so /usr/lib/libc.a /usr/lib/libc_nonshared.a /usr/lib/libm.so /usr/lib/libm.a
    ;;
*)
    export DEBIAN_FRONTEND=noninteractive
    apt-get update -qq
    apt-get install -y -qq --no-install-recommends libgl1 libegl1 libfontconfig1 libfreetype6 libx11-6 libxkbcommon0 \
        libglib2.0-0 libdbus-1-3 >/dev/null
    ;;
esac
for tool in cc gcc g++ clang tcc ld c99; do
    ! command -v "$tool" >/dev/null || { echo "a compiler tool is still here: $tool"; exit 1; }
done
[ ! -e /usr/include/stdlib.h ] || { echo "libc headers are still here"; exit 1; }
echo "system: $(. /etc/os-release; echo "$PRETTY_NAME"), no compiler, no libc headers"

cd /t && APPIMAGE_EXTRACT_AND_RUN=1 ./app.AppImage --appimage-extract >/dev/null
export UC2_DATA_DIR=/t/data HOME=/t/home QT_QPA_PLATFORM=offscreen UC2_LAUNCHER_BUILD_ISO=/game.iso
mkdir -p "$HOME"
start=$(date +%s)
/t/squashfs-root/AppRun
echo "build time: $(( $(date +%s) - start )) s ($(nproc) CPUs)"
echo "first compile:"; grep -m1 " -c " /t/data/game/build.log | cut -c1-420
echo "link:"; grep -m1 " -shared " /t/data/game/build.log | cut -c1-200
so=/t/data/game/uc2_game.so
ls -l "$so"
/t/squashfs-root/usr/bin/uc2-run --iso /game.iso --game "$so" --info | head -20
cp "$so" /t/uc2_game.so
echo "OK: $IMAGE"
'
# The imports are read here, where binutils is: the system under test has none.
if [ -n "${UC2_KEEP_GAME_LIB:-}" ]; then cp -- "$work/uc2_game.so" "$UC2_KEEP_GAME_LIB"; echo "kept: $UC2_KEEP_GAME_LIB"; fi
echo "imports of uc2_game.so:"
objdump -T "$work/uc2_game.so" | awk '/\*UND\*/ {print "  " $(NF-1) " " $NF}'
