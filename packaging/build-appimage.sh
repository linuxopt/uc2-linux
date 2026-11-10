#!/usr/bin/env bash
# Builds out/UC2-Native-x86_64.AppImage (launcher + xrecomp + profiles; never any game data).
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
while read -r name url sha; do
    case "$name" in ''|'#'*) continue ;; esac
    f=$tools/$name
    if [ ! -f "$f" ]; then
        echo ">> downloading $name"
        curl -fL -o "$f.part" "$url"
        mv "$f.part" "$f"
    fi
    actual=$(sha256sum "$f" | cut -d' ' -f1)
    if [ "$actual" != "$sha" ]; then
        echo "sha256 mismatch for $f" >&2
        echo "  expected: $sha" >&2
        echo "  actual:   $actual" >&2
        exit 1
    fi
    chmod +x "$f"
done < "$here/tools.lock"

# --- build -----------------------------------------------------------------------------
(cd "$repo" && cargo build --release -p xrecomp)
cmake -S "$repo/launcher" -B "$cmake_dir" -DCMAKE_BUILD_TYPE=Release
cmake --build "$cmake_dir" --target uc2-launcher -j "$(nproc)"

# --- AppDir ----------------------------------------------------------------------------
rm -rf "$appdir"
mkdir -p "$appdir/usr/bin" "$appdir/usr/share/uc2-native/profiles"
install -m755 "$cmake_dir/uc2-launcher" "$appdir/usr/bin/uc2-launcher"
install -m755 "$repo/target/release/xrecomp" "$appdir/usr/bin/xrecomp"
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
export QMAKE
QMAKE=$(command -v qmake6)
export QML_SOURCES_PATHS="$repo/launcher/qml"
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
    --desktop-file "$here/uc2-native.desktop" \
    --icon-file "$icondir/uc2-native.svg" \
    --custom-apprun "$here/AppRun" \
    --plugin qt

# --- pack ------------------------------------------------------------------------------
mkdir -p "$repo/out"
ARCH=x86_64 "$tools/appimagetool-x86_64.AppImage" "$appdir" "$out"
echo ">> built $out"
