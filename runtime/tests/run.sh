#!/usr/bin/env bash
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$here/../.." && pwd)"
out="${UC2_BUILD_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/uc2-native-build}/runtime-tests"
mkdir -p "$out"
FLAGS=(-std=c11 -O1 -fPIC -fno-strict-aliasing -fwrapv -ffp-model=strict -mno-red-zone)
if clang "${FLAGS[@]}" -Wall -Wextra -Werror -I "$root/runtime/include" \
    "$here/guest_abi_test.c" "$root/runtime/stub/stub_runtime.c" -o "$out/guest_abi_test" \
   && "$out/guest_abi_test"; then
  echo "PASS"
else
  echo "FAIL"
  exit 1
fi
