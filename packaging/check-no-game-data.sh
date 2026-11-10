#!/usr/bin/env bash
# Usage: check-no-game-data.sh <AppImage>
# Extracts the AppImage and fails if it contains anything that looks like game data.
set -euo pipefail

[ $# -eq 1 ] || { echo "usage: $0 <AppImage>" >&2; exit 2; }
image=$(readlink -f -- "$1")
[ -f "$image" ] || { echo "not a file: $image" >&2; exit 2; }

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

(cd "$tmp" && APPIMAGE_EXTRACT_AND_RUN=1 "$image" --appimage-extract >/dev/null)
root="$tmp/squashfs-root"
[ -d "$root" ] || { echo "extraction failed" >&2; exit 2; }

fail=0

# Forbidden extensions (case-insensitive).
while IFS= read -r -d '' f; do
    echo "FORBIDDEN EXTENSION: ${f#"$root"/}"; fail=1
done < <(find "$root" -type f \( -iname '*.xbe' -o -iname '*.iso' -o -iname '*.u' -o -iname '*.ukx' \
    -o -iname '*.usx' -o -iname '*.utx' -o -iname '*.uax' -o -iname '*.ut2' -o -iname '*.xmv' \
    -o -iname '*.xpr' \) -print0)

# Size cap, XBE magic at offset 0, and (non-ELF files only) the XDVDFS marker string.
# ELF files are skipped for the marker search: libraries may legitimately contain the string.
printf 'XBEH' > "$tmp/xbeh.ref"
printf '\177ELF' > "$tmp/elf.ref"
while IFS= read -r -d '' f; do
    rel=${f#"$root"/}
    if [ "$(stat -c %s -- "$f")" -gt $((512 * 1024 * 1024)) ]; then
        echo "TOO LARGE (>512 MiB): $rel"; fail=1
    fi
    if head -c 4 -- "$f" | cmp -s -n 4 - "$tmp/xbeh.ref"; then
        echo "XBEH MAGIC: $rel"; fail=1
    fi
    if ! head -c 4 -- "$f" | cmp -s -n 4 - "$tmp/elf.ref"; then
        if grep -qaF 'MICROSOFT*XBOX*MEDIA' -- "$f"; then
            echo "XDVDFS MARKER: $rel"; fail=1
        fi
    fi
done < <(find "$root" -type f -print0)

if [ "$fail" -ne 0 ]; then
    echo "check-no-game-data: FAILED" >&2
    exit 1
fi
echo "check-no-game-data: OK (no game data in $(basename -- "$image"))"
