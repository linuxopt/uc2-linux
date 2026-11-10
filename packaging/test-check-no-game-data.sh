#!/usr/bin/env bash
# Regression test for check-no-game-data.sh (R60). Builds throwaway AppImages with the
# pinned appimagetool (fetched by build-appimage.sh into the build dir's tools/, R11/R51)
# and asserts the guard's verdict for each. All work happens in a fresh directory whose
# path has spaces, parentheses and a comma; it is removed on exit.
#
# Fail cases: a `.xbe` name, an XBEH header, the XDVDFS marker mid-file in a non-ELF file,
# a file over 512 MiB (sparse). Pass cases: an ELF-headed file containing the marker, a
# file beginning `XBE\0H`, a clean file.
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
root=${UC2_BUILD_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/uc2-native-build}
tool=$root/tools/appimagetool-x86_64.AppImage
guard=$here/check-no-game-data.sh

sha=$(awk '$1 == "appimagetool-x86_64.AppImage" { print $3 }' "$here/tools.lock")
if [ ! -f "$tool" ]; then
    echo "missing $tool: run packaging/build-appimage.sh once to fetch the pinned tools" >&2
    exit 2
fi
if [ "$(sha256sum "$tool" | cut -d' ' -f1)" != "$sha" ]; then
    echo "sha256 mismatch for $tool (expected $sha from tools.lock)" >&2
    exit 2
fi

mkdir -p "$root"
work=$(mktemp -d "$root/guard test (x, y) XXXXXX")
trap 'rm -rf "$work"' EXIT
# The guard extracts into mktemp -d: keep the 513 MiB case off a RAM-backed /tmp.
mkdir "$work/tmp"
export TMPDIR="$work/tmp"
export APPIMAGE_EXTRACT_AND_RUN=1

# build NAME FILE CONTENT-COMMAND...: an AppImage "NAME (test).AppImage" holding FILE
# (relative to usr/share/data) written by CONTENT-COMMAND with FILE's path appended.
build() {
    local name=$1 file=$2
    shift 2
    local d="$work/$name (test).AppDir"
    mkdir -p "$d/usr/share/data"
    printf '#!/bin/sh\nexit 0\n' > "$d/AppRun"
    chmod +x "$d/AppRun"
    printf '[Desktop Entry]\nType=Application\nName=Guard test\nExec=AppRun\nIcon=guard-test\nCategories=Game;\n' \
        > "$d/guard-test.desktop"
    cp "$here/icon.svg" "$d/guard-test.svg"
    "$@" "$d/usr/share/data/$file"
    if ! ARCH=x86_64 "$tool" --no-appstream "$d" "$work/$name (test).AppImage" \
        > "$work/$name.log" 2>&1; then
        cat "$work/$name.log" >&2
        echo "appimagetool failed for $name" >&2
        exit 2
    fi
}

clean() { printf 'just some launcher data\n' > "$1"; }
xbeh() { printf 'XBEH\0\0\0\0rest of a header' > "$1"; }
xbe_nul_h() { printf 'XBE\0H not the magic' > "$1"; }
marker_mid() { { printf 'some bytes first '; printf 'MICROSOFT*XBOX*MEDIA'; printf ' and after'; } > "$1"; }
elf_marker() { { printf '\177ELF\1\1\1'; printf 'MICROSOFT*XBOX*MEDIA'; } > "$1"; }
huge() { truncate -s $((513 * 1024 * 1024)) "$1"; }

failures=0
# expect VERDICT NAME: run the guard on NAME's AppImage; VERDICT is pass (exit 0) or
# fail (exit 1).
expect() {
    local verdict=$1 name=$2 code=0
    "$guard" "$work/$name (test).AppImage" > "$work/$name.guard" 2>&1 || code=$?
    local want=0
    [ "$verdict" = fail ] && want=1
    if [ "$code" -eq "$want" ]; then
        echo "ok   $verdict  $name: $(head -n 1 "$work/$name.guard")"
    else
        echo "FAIL $name: expected $verdict (exit $want), got exit $code:" >&2
        cat "$work/$name.guard" >&2
        failures=$((failures + 1))
    fi
}

build "xbe name" "default.xbe" clean
build "xbeh header" "header.bin" xbeh
build "marker mid-file" "image part.bin" marker_mid
build "over 512 MiB" "big (sparse).bin" huge
build "elf with marker" "libthing.so" elf_marker
build "xbe nul h" "almost.bin" xbe_nul_h
build "clean" "notes, v1 (final).txt" clean

expect fail "xbe name"
expect fail "xbeh header"
expect fail "marker mid-file"
expect fail "over 512 MiB"
expect pass "elf with marker"
expect pass "xbe nul h"
expect pass "clean"

if [ "$failures" -ne 0 ]; then
    echo "test-check-no-game-data: $failures case(s) FAILED" >&2
    exit 1
fi
echo "test-check-no-game-data: all 7 cases OK"
