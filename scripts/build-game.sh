#!/usr/bin/env bash
# Builds the recompiled game from a disc image on this machine:
#   scripts/build-game.sh ISO OUTDIR
# writes OUTDIR/gen (lifted C), OUTDIR/uc2_game.so and OUTDIR/libuc2rt.so.
# Nothing from the disc is ever written into the repository.
set -euo pipefail

[ $# -eq 2 ] || { echo "usage: $0 ISO OUTDIR" >&2; exit 2; }
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
iso="$(realpath -- "$1")"
[ -e "$iso" ] || { echo "$0: no such disc image: $1" >&2; exit 2; }
mkdir -p -- "$2"
out="$(cd -- "$2" && pwd)"
build="${UC2_BUILD_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/uc2-native-build}"
jobs="$(nproc)"

# 1. The runtime library (no tests: no Catch2 fetch needed).
rt="$build/runtime-lib"
# Output is kept in a log and shown only when a step fails.
quiet() { local log="$1"; shift; "$@" >"$log" 2>&1 || { cat "$log" >&2; echo "FAIL: $*" >&2; return 1; }; }
mkdir -p "$rt"
gen=(); command -v ninja >/dev/null && gen=(-G Ninja)
quiet "$rt/configure.log" cmake -S "$root/runtime" -B "$rt" "${gen[@]}" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DUC2_BUILD_TESTS=OFF
quiet "$rt/build.log" cmake --build "$rt" -j"$jobs" --target uc2rt uc2-run

# 2. The release recompiler (cargo is a no-op when it is up to date).
quiet "$rt/cargo.log" cargo build --release -p xrecomp --manifest-path "$root/Cargo.toml"
xrecomp="$root/target/release/xrecomp"
[ -x "$xrecomp" ] || xrecomp="$(cargo metadata --manifest-path "$root/Cargo.toml" --format-version 1 --no-deps |
  python3 -c 'import json,sys; print(json.load(sys.stdin)["target_directory"])')/release/xrecomp"

# 3. Lift. xrecomp exits 3 when some instructions are unimplemented (it still
# writes its output); under `set -e` that aborts this script loudly here.
rm -rf -- "$out/gen" "$out/obj"
# Entry points the runtime found at run time (indirect calls the discovery
# missed): UC2_HINTS, default <data dir>/build/hints.txt.
hints="${UC2_HINTS:-${XDG_DATA_HOME:-$HOME/.local/share}/uc2-native/build/hints.txt}"
hint_args=()
[[ -f "$hints" ]] && hint_args=(--hints "$hints")
# UC2_TRACE_FUNCS=FILE: a diagnostics build that logs entries into the listed
# functions (one hex address per line).
[[ -n "${UC2_TRACE_FUNCS:-}" ]] && hint_args+=(--trace "$UC2_TRACE_FUNCS")
"$xrecomp" lift "$iso" -o "$out/gen" --check-ret "${hint_args[@]}"

# 4. Compile the shards in parallel with the single-sourced flags.
mapfile -t flags < "$out/gen/cflags.txt"
# The game library is built at -O2 (UC2_GAME_OPT overrides it), not the
# recompiler's -O1 for its own tests: in a CTF match it needs about 8% less
# CPU, and the whole build still takes well under a minute.
opt="${UC2_GAME_OPT:--O2}"
for i in "${!flags[@]}"; do [[ "${flags[$i]}" == -O* ]] && flags[$i]="$opt"; done
mkdir -p -- "$out/obj"
export UC2_CC_FLAGS
UC2_CC_FLAGS="$(printf '%s\n' "${flags[@]}" "-I$root/runtime/include")"
export UC2_OBJ_DIR="$out/obj"
# NUL-separated: paths contain spaces, commas and parentheses.
find "$out/gen" -maxdepth 1 \( -name 'shard_*.c' -o -name 'functions.c' \) -print0 | sort -z |
  xargs -0 -n1 -P"$jobs" bash -c '
    mapfile -t f <<< "$UC2_CC_FLAGS"
    clang "${f[@]}" -c "$1" -o "$UC2_OBJ_DIR/$(basename "$1" .c).o"
  ' _

# 5. Link against libuc2rt.so, found next to the game through $ORIGIN.
shopt -s nullglob
objs=("$out/obj"/*.o)
[ "${#objs[@]}" -gt 0 ] || { echo "$0: no objects were compiled" >&2; exit 1; }
cp -f -- "$rt/libuc2rt.so" "$out/libuc2rt.so"
clang "${flags[@]}" -shared -Wl,--no-undefined "${objs[@]}" \
  -L"$rt" -luc2rt -Wl,-rpath,'$ORIGIN' -o "$out/uc2_game.so"
echo "built $out/uc2_game.so (${#objs[@]} objects)"
