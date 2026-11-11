#!/usr/bin/env bash
# Boots the game repeatedly, rebuilding with each newly found entry point
# (exit 71: indirect miss -> hints.txt) until the run ends some other way.
#
#   scripts/boot-loop.sh ISO [extra uc2-run args...]
#
# Uses the R11 build dir for the game and a separate data dir, so it never
# touches your real saves. Prints the final exit code and the log tail.
set -euo pipefail
iso="$(realpath -- "$1")"; shift
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
build="${UC2_BUILD_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/uc2-native-build}"
data="${UC2_BOOT_DATA:-$build/boot-data}"
export UC2_HINTS="$data/build/hints.txt"
max="${UC2_BOOT_ROUNDS:-40}"
for ((round = 1; round <= max; round++)); do
  "$here/build-game.sh" "$iso" "$build/game" >"$build/build-game.log" 2>&1 \
    || { echo "build failed:"; tail -20 "$build/build-game.log"; exit 1; }
  set +e
  timeout "${UC2_BOOT_TIMEOUT:-120}" "$build/runtime-lib/uc2-run" --iso "$iso" --game "$build/game/uc2_game.so" --data-dir "$data" \
      --log "$build/boot.log" "$@" >"$build/boot.out" 2>&1
  rc=$?
  set -e
  hints=$(wc -l <"$UC2_HINTS" 2>/dev/null || echo 0)
  echo "round $round: exit $rc, $hints hint(s)"
  [[ $rc -eq 71 ]] || break
done
echo "--- uc2-run output"; tail -8 "$build/boot.out"
echo "--- log tail"; tail -12 "$build/boot.log"
exit "$rc"
