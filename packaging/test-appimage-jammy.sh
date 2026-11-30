#!/usr/bin/env bash
# Runs the AppImage on a plain Ubuntu 22.04 (glibc 2.35), the oldest system it
# supports, in a container with the libraries a desktop install has:
#
#   packaging/test-appimage-jammy.sh [APPIMAGE] [ISO]
#
#  1. uc2-run, xrecomp and the launcher's libraries load (no "GLIBC_x not
#     found"), and the launcher starts (offscreen) and keeps running;
#  2. with an ISO: xrecomp identifies the disc, and the game is built as the
#     launcher's "Build the game" does, with 22.04's own gcc 11: lift, compile
#     every shard, link against the bundled runtime. Nothing from the disc
#     leaves the container's temporary folder.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(dirname "$here")
appimage=$(readlink -f -- "${1:-$repo/out/UC2-Native-x86_64.AppImage}")
iso=${2:-}
[ -f "$appimage" ] || { echo "no AppImage at $appimage" >&2; exit 2; }
command -v podman >/dev/null || { echo "error: podman not found" >&2; exit 1; }

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cp -- "$appimage" "$work/app.AppImage"
mounts=(-v "$work:/t")
[ -n "$iso" ] && mounts+=(-v "$(readlink -f -- "$iso"):/game.iso:ro")

podman run --rm "${mounts[@]}" -e HAVE_ISO="${iso:+1}" docker.io/library/ubuntu:22.04 bash -euo pipefail -c '
export DEBIAN_FRONTEND=noninteractive
# What a desktop has: GL/EGL, fonts, X11/xcb, Vulkan loader, audio, D-Bus.
apt-get update -qq
apt-get install -y -qq --no-install-recommends libgl1 libegl1 libfontconfig1 libfreetype6 libx11-6 libx11-xcb1 \
    libxkbcommon0 libxkbcommon-x11-0 libxcb1 libxcb-cursor0 libxcb-icccm4 libxcb-image0 libxcb-keysyms1 \
    libxcb-render-util0 libxcb-shape0 libxcb-xinerama0 libxcb-randr0 libxcb-xkb1 libvulkan1 libasound2 \
    libdbus-1-3 libglib2.0-0 libwayland-client0 libwayland-cursor0 libwayland-egl1 ${HAVE_ISO:+gcc libc6-dev} >/dev/null
echo "glibc: $(ldd --version | head -1)"
cd /t && APPIMAGE_EXTRACT_AND_RUN=1 ./app.AppImage --appimage-extract >/dev/null
U=/t/squashfs-root/usr
bad=0
for f in "$U"/bin/* "$U"/lib/*.so* $(find "$U"/plugins -name "*.so"); do
    if ldd "$f" 2>&1 | grep -q "not found"; then echo "MISSING for $f:"; ldd "$f" | grep "not found"; bad=1; fi
done
[ "$bad" = 0 ] || { echo "missing libraries on Ubuntu 22.04"; exit 1; }
echo "all bundled binaries and plugins resolve their libraries"
"$U/bin/uc2-run" --help >/dev/null 2>&1 || true
"$U/bin/uc2-run" 2>&1 | grep -qi "GLIBC" && { echo "uc2-run: glibc too old"; exit 1; }
echo "uc2-run starts"
set +e
QT_QPA_PLATFORM=offscreen timeout 6 /t/squashfs-root/AppRun >/t/launcher.out 2>&1
code=$?
set -e
if [ "$code" = 124 ]; then echo "launcher runs (still running after 6 s)"; else echo "launcher exited $code:"; cat /t/launcher.out; exit 1; fi
if [ -n "${HAVE_ISO:-}" ]; then
    "$U/bin/xrecomp" identify /game.iso | head -c 300; echo
    mkdir -p /t/game/obj
    "$U/bin/xrecomp" lift /game.iso -o /t/game/gen --check-ret >/t/lift.log 2>&1 || { tail -5 /t/lift.log; exit 1; }
    # The launcher maps the lifted code'"'"'s clang flags for gcc (GameBuilder::compilerFor).
    flags=$(sed -e "s/^-O.*/-O2/" -e "s/^-ffp-model=strict$/-ffp-contract=off\n-frounding-math/" /t/game/gen/cflags.txt | tr "\n" " ")
    echo "compiling with $(gcc --version | head -1)"
    ls /t/game/gen/shard_*.c /t/game/gen/functions.c | xargs -P"$(nproc)" -I{} sh -c "gcc $flags -I$U/include -c {} -o /t/game/obj/\$(basename {} .c).o"
    gcc $flags -shared -Wl,--no-undefined /t/game/obj/*.o -L"$U/lib" -luc2rt -Wl,-rpath,\$ORIGIN -o /t/game/uc2_game.so
    echo "game built with gcc on Ubuntu 22.04: $(du -h /t/game/uc2_game.so | cut -f1)"
fi
echo "Ubuntu 22.04: OK"
'
