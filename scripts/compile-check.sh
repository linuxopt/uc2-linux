#!/usr/bin/env bash
# Compiles the output of `xrecomp lift` (shard_*.c + functions.c) warning-free
# and links it with the stub runtime into <dir>/uc2_game_check.so.
set -euo pipefail

[ $# -eq 1 ] || { echo "usage: $0 <lift-output-dir>" >&2; exit 2; }
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
dir="$(cd "$1" && pwd)"
obj="$dir/obj"
so="$dir/uc2_game_check.so"
start=$(date +%s.%N)

mapfile -t flags < "$dir/cflags.txt"
rm -rf "$obj"
mkdir -p "$obj"
export CC_FLAGS_JOINED
CC_FLAGS_JOINED="$(printf '%s\n' "${flags[@]}" "-I$root/runtime/include" -Wall -Wextra -Werror)"
export OBJ_DIR="$obj"

# NUL-separated: paths contain spaces, commas and parentheses.
find "$dir" -maxdepth 1 \( -name 'shard_*.c' -o -name 'functions.c' \) -print0 | sort -z |
  xargs -0 -n1 -P"$(nproc)" bash -c '
    mapfile -t f <<< "$CC_FLAGS_JOINED"
    clang "${f[@]}" -c "$1" -o "$OBJ_DIR/$(basename "$1" .c).o"
  ' _

shopt -s nullglob
objs=("$obj"/*.o)
clang "${flags[@]}" "-I$root/runtime/include" -Wall -Wextra -Werror -shared -Wl,--no-undefined \
  "${objs[@]}" "$root/runtime/stub/stub_runtime.c" -o "$so"

end=$(date +%s.%N)
printf 'elapsed=%.1fs objects=%d so=%s size=%d\n' \
  "$(awk "BEGIN{print $end - $start}")" "${#objs[@]}" "$so" "$(stat -c %s "$so")"
