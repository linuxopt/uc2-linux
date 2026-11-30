#!/usr/bin/env bash
# Usage: check-glibc.sh <AppDir or AppImage> [max glibc] [max GLIBCXX]
#
# Fails when any ELF file in the AppDir (or the extracted AppImage) needs a
# newer glibc or C++ library than the oldest systems the AppImage supports.
# Neither is bundled: they always come from the player's system. Defaults:
# glibc 2.35 and GLIBCXX_3.4.30 (GCC 11), what Ubuntu 22.04 ships
# (UC2_MAX_GLIBC / UC2_MAX_GLIBCXX override them).
set -euo pipefail

[ $# -ge 1 ] && [ $# -le 3 ] || { echo "usage: $0 <AppDir|AppImage> [max glibc] [max GLIBCXX]" >&2; exit 2; }
target=$(readlink -f -- "$1")
max_glibc=${2:-${UC2_MAX_GLIBC:-2.35}}
max_cxx=${3:-${UC2_MAX_GLIBCXX:-3.4.30}}
command -v objdump >/dev/null || { echo "objdump not found (binutils)" >&2; exit 2; }

tmp=""
if [ -f "$target" ]; then
    tmp=$(mktemp -d)
    trap 'rm -rf "$tmp"' EXIT
    (cd "$tmp" && APPIMAGE_EXTRACT_AND_RUN=1 "$target" --appimage-extract >/dev/null)
    root="$tmp/squashfs-root"
else
    root="$target"
fi
[ -d "$root" ] || { echo "no AppDir at $root" >&2; exit 2; }

# a <= b for dotted versions.
vle() { [ "$(printf '%s\n%s\n' "$1" "$2" | sort -V | head -1)" = "$1" ]; }

fail=0 newest_glibc=0 newest_cxx=0
while IFS= read -r -d '' f; do
    head -c 4 -- "$f" | grep -q $'\x7fELF' || continue
    syms=$(objdump -T -- "$f" 2>/dev/null || true)
    g=$(grep -o 'GLIBC_[0-9.]*' <<<"$syms" | sed 's/GLIBC_//' | sort -V | tail -1 || true)
    c=$(grep -o 'GLIBCXX_[0-9.]*' <<<"$syms" | sed 's/GLIBCXX_//' | sort -V | tail -1 || true)
    rel=${f#"$root"/}
    if [ -n "$g" ]; then
        vle "$newest_glibc" "$g" && newest_glibc=$g
        vle "$g" "$max_glibc" || { echo "NEEDS GLIBC $g (> $max_glibc): $rel"; fail=1; }
    fi
    if [ -n "$c" ]; then
        vle "$newest_cxx" "$c" && newest_cxx=$c
        vle "$c" "$max_cxx" || { echo "NEEDS GLIBCXX $c (> $max_cxx): $rel"; fail=1; }
    fi
done < <(find "$root" -type f -print0)

if [ "$fail" -ne 0 ]; then
    echo "check-glibc: FAILED: the AppImage would not start on systems with glibc $max_glibc / GLIBCXX $max_cxx" >&2
    exit 1
fi
echo "check-glibc: OK (newest needed: glibc $newest_glibc, GLIBCXX $newest_cxx; limits $max_glibc / $max_cxx)"
