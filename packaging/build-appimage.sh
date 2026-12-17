#!/usr/bin/env bash
# Builds out/UC2-Native-x86_64.AppImage (launcher + game runtime + xrecomp + profiles;
# never any game data).
# Tools and the AppDir live outside the repo (R50): Qt tooling breaks on paths with
# commas/parentheses, and the repo path has them.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(dirname "$here")
root=${UC2_BUILD_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/uc2-native-build}
tools=$root/tools
appdir=$root/appdir
cmake_dir=$root/launcher-release
out=$repo/out/UC2-Native-x86_64.AppImage
mkdir -p "$tools" "$root"

# --- tools: download missing ones (R51), verify sha256 against tools.lock --------------
while read -r name url sha || [ -n "$name" ]; do
    case "$name" in ''|'#'*) continue ;; esac
    # UC2_NO_TOOLCHAIN=1: quick builds without the bundled C toolchain (below).
    case "$name" in llvm-project-*) [ -n "${UC2_NO_TOOLCHAIN:-}" ] && continue ;; esac
    f=$tools/$name
    fresh=0
    if [ ! -f "$f" ]; then
        fresh=1
        echo ">> downloading $name"
        curl -fL -o "$f.part" "$url"
        mv "$f.part" "$f"
    fi
    actual=$(sha256sum "$f" | cut -d' ' -f1)
    if [ "$actual" != "$sha" ]; then
        echo "sha256 mismatch for $f" >&2
        echo "  expected: $sha" >&2
        echo "  actual:   $actual" >&2
        # A file we just downloaded is bad: remove it. A pre-existing one is left alone.
        if [ "$fresh" = 1 ]; then rm -f "$f"; echo "  (removed fresh download)" >&2; fi
        exit 1
    fi
    case "$name" in *.AppImage) chmod +x "$f" ;; esac
done < "$here/tools.lock"

# --- build -----------------------------------------------------------------------------
(cd "$repo" && cargo build --release -p xrecomp)
cmake -S "$repo/launcher" -B "$cmake_dir" -DCMAKE_BUILD_TYPE=Release
cmake --build "$cmake_dir" --target uc2-launcher -j "$(nproc)"
# The game runtime (uc2-run + libuc2rt.so): the Play button runs uc2-run from
# next to the launcher. Same configuration as scripts/build-game.sh.
rt_dir=$root/runtime-lib
gen=(); command -v ninja >/dev/null && gen=(-G Ninja)
cmake -S "$repo/runtime" -B "$rt_dir" "${gen[@]}" -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DUC2_BUILD_TESTS=OFF
cmake --build "$rt_dir" --target uc2rt uc2-run -j "$(nproc)"

# --- AppDir ----------------------------------------------------------------------------
rm -rf "$appdir"
mkdir -p "$appdir/usr/bin" "$appdir/usr/lib" "$appdir/usr/share/uc2-native/profiles"
install -m755 "$cmake_dir/uc2-launcher" "$appdir/usr/bin/uc2-launcher"
install -m755 "${CARGO_TARGET_DIR:-$repo/target}/release/xrecomp" "$appdir/usr/bin/xrecomp"
install -m755 "$rt_dir/uc2-run" "$appdir/usr/bin/uc2-run"
install -m755 "$rt_dir/libuc2rt.so" "$appdir/usr/lib/libuc2rt.so"
# The header the lifted game code includes: the launcher builds the game from
# the player's disc with it (GameBuilder).
install -Dm644 "$repo/runtime/include/uc2rt/guest.h" "$appdir/usr/include/uc2rt/guest.h"
# Strip our own binaries with host strip (linuxdeploy's bundled strip is too old, see NO_STRIP).
strip "$appdir/usr/bin/uc2-launcher" "$appdir/usr/bin/xrecomp" "$appdir/usr/bin/uc2-run"
strip --strip-unneeded "$appdir/usr/lib/libuc2rt.so"
install -m644 "$repo"/profiles/*.toml "$appdir/usr/share/uc2-native/profiles/"
# linuxdeploy names the icon after the file, so stage it as uc2-native.svg.
icondir=$root/icon
mkdir -p "$icondir"
cp "$here/icon.svg" "$icondir/uc2-native.svg"

# AppImage tools may not have FUSE available; run them extracted.
export APPIMAGE_EXTRACT_AND_RUN=1
# linuxdeploy's bundled strip is too old for modern DT_RELR libraries (.relr.dyn) and
# fails on the host's system libs, so skip stripping.
export NO_STRIP=1
export PATH="$tools:$PATH"   # so linuxdeploy finds linuxdeploy-plugin-qt
# QMAKE from the environment (the build container's Qt), else qmake6 from PATH.
if [ -z "${QMAKE:-}" ]; then
    QMAKE=$(command -v qmake6) || { echo "error: qmake6 not found in PATH (install Qt 6 development tools)" >&2; exit 1; }
fi
export QMAKE
export QML_SOURCES_PATHS="$repo/launcher/qml"
# Where the plugin finds our own QML module (UC2Launcher/qmldir) so it does not report
# "Missing qml module" for it.
export QML_MODULES_PATHS="$cmake_dir"
qt_plugdir=$("$QMAKE" -query QT_INSTALL_PLUGINS)
# Platform plugins besides the default xcb: wayland for Wayland desktops, and offscreen so
# the packaged app can be smoke-tested headlessly (QT_QPA_PLATFORM=offscreen).
extra=libqoffscreen.so
for w in libqwayland-generic.so libqwayland.so; do
    if [ -f "$qt_plugdir/platforms/$w" ]; then extra="$w;$extra"; break; fi
done
export EXTRA_PLATFORM_PLUGINS=$extra

"$tools/linuxdeploy-x86_64.AppImage" --appdir "$appdir" \
    --executable "$appdir/usr/bin/uc2-launcher" \
    --executable "$appdir/usr/bin/uc2-run" \
    --library "$appdir/usr/lib/libuc2rt.so" \
    --desktop-file "$here/uc2-native.desktop" \
    --icon-file "$icondir/uc2-native.svg" \
    --custom-apprun "$here/AppRun" \
    --plugin qt

# --- wayland sub-plugins (R53) ------------------------------------------------------------
# libqwayland.so needs the shell/decoration/graphics sub-plugin dirs at runtime.
# linuxdeploy-plugin-qt does not deploy them (EXTRA_QT_PLUGINS/EXTRA_QT_MODULES did not
# help with this Qt), so copy them, fix their rpath, and let linuxdeploy resolve the
# extra libraries they need (Qt6WlShellIntegration, Qt6Svg, wayland-egl).
if [ -f "$appdir/usr/plugins/platforms/libqwayland.so" ] || [ -f "$appdir/usr/plugins/platforms/libqwayland-generic.so" ]; then
    command -v patchelf >/dev/null || { echo "error: patchelf not found (needed for wayland sub-plugins)" >&2; exit 1; }
    qt_libdir=$("$QMAKE" -query QT_INSTALL_LIBS)
    for d in wayland-shell-integration wayland-decoration-client wayland-graphics-integration-client; do
        mkdir -p "$appdir/usr/plugins/$d"
        cp "$qt_plugdir/$d"/*.so "$appdir/usr/plugins/$d/"
        for so in "$appdir/usr/plugins/$d"/*.so; do patchelf --set-rpath '$ORIGIN/../../lib' "$so"; done
    done
    libs=()
    for l in libQt6WlShellIntegration.so.6 libQt6WaylandEglClientHwIntegration.so.6 libQt6OpenGL.so.6 libQt6Svg.so.6; do
        [ -e "$qt_libdir/$l" ] && libs+=(--library "$qt_libdir/$l")
    done
    for l in /usr/lib/libwayland-egl.so.1 /usr/lib64/libwayland-egl.so.1 /usr/lib/x86_64-linux-gnu/libwayland-egl.so.1; do
        [ -e "$l" ] && { libs+=(--library "$l"); break; }
    done
    "$tools/linuxdeploy-x86_64.AppImage" --appdir "$appdir" "${libs[@]}"
fi

# --- C toolchain (R64) -----------------------------------------------------------------
# clang + lld and a minimal sysroot, so the launcher can build the game where the
# system has no compiler (SteamOS). Built once from the pinned LLVM source (cached in
# $root/toolchain), added after linuxdeploy: it is no one's dependency to resolve.
# Its executables need nothing but glibc, and check-glibc.sh below covers them.
if [ -z "${UC2_NO_TOOLCHAIN:-}" ]; then
    "$here/build-toolchain.sh" "$tools/llvm-project-18.1.8.src.tar.xz" "$root/toolchain"
    cp -r "$root/toolchain/uc2-toolchain" "$appdir/usr/lib/uc2-toolchain"
fi

# --- oldest systems --------------------------------------------------------------------
# With UC2_MAX_GLIBC set (packaging/build-appimage-container.sh sets 2.35), no
# file may need a newer glibc or GLIBCXX than that: neither is bundled.
if [ -n "${UC2_MAX_GLIBC:-}" ]; then
    "$here/check-glibc.sh" "$appdir"
fi

# --- pack ------------------------------------------------------------------------------
mkdir -p "$repo/out"
# Pack under a temporary name, then rename over the old file: a running copy
# of the AppImage (e.g. an open launcher) keeps its inode and is not disturbed.
tmp_out="$out.tmp.$$"
trap 'rm -f -- "$tmp_out"' EXIT
ARCH=x86_64 "$tools/appimagetool-x86_64.AppImage" "$appdir" "$tmp_out"
mv -f -- "$tmp_out" "$out"
trap - EXIT
echo ">> built $out"
