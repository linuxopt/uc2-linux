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

# XBE magic at offset 0.
while IFS= read -r -d '' f; do
    if [ "$(head -c 4 -- "$f" 2>/dev/null | tr -d '\0')" = "XBEH" ]; then
        echo "XBEH MAGIC: ${f#"$root"/}"; fail=1
    fi
done < <(find "$root" -type f -print0)

# Xbox disc image marker string.
while IFS= read -r -d '' f; do
    echo "XDVDFS MARKER: ${f#"$root"/}"; fail=1
done < <(grep -rlaF --null 'MICROSOFT*XBOX*MEDIA' "$root" 2>/dev/null || true)

if [ "$fail" -ne 0 ]; then
    echo "check-no-game-data: FAILED" >&2
    exit 1
fi
echo "check-no-game-data: OK (no game data in $(basename -- "$image"))"
