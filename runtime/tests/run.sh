#!/usr/bin/env bash
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$here/../.." && pwd)"
out="${UC2_BUILD_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/uc2-native-build}/runtime-tests"
mkdir -p "$out"
FLAGS=(-std=c11 -O1 -fPIC -fno-strict-aliasing -fwrapv -ffp-model=strict -mno-red-zone)
clang++ -std=c++20 -O1 -fPIC -Wall -Wextra -Werror -I "$root/runtime/include" -c \
  "$here/guest_abi_cxx.cpp" -o "$out/guest_abi_cxx.o"
syms="$(nm "$out/guest_abi_cxx.o")"
if ! grep -qE ' T uc2_unimpl$' <<<"$syms" || grep -q '_Z.*uc2_' <<<"$syms"; then
  echo "C++ linkage check failed:" >&2; echo "$syms" >&2; echo "FAIL"; exit 1
fi
# The M1 stub runtime must keep linking against the current guest.h.
if clang "${FLAGS[@]}" -Wall -Wextra -Werror -I "$root/runtime/include" \
    "$here/guest_abi_test.c" "$root/runtime/stub/stub_runtime.c" -o "$out/guest_abi_test" \
   && "$out/guest_abi_test"; then
  :
else
  echo "FAIL"
  exit 1
fi

# The M2 runtime: configure, build and ctest the CMake project in the R11 build dir.
cmake_build="${UC2_BUILD_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/uc2-native-build}/runtime"
# Output is kept in a log and shown only when a step fails.
quiet() { local log="$1"; shift; "$@" >"$log" 2>&1 || { cat "$log" >&2; echo "FAIL: $*" >&2; return 1; }; }
mkdir -p "$cmake_build"
gen=(); command -v ninja >/dev/null && gen=(-G Ninja)
quiet "$cmake_build/configure.log" cmake -S "$root/runtime" -B "$cmake_build" "${gen[@]}" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
quiet "$cmake_build/build.log" cmake --build "$cmake_build" -j"$(nproc)"
ctest --test-dir "$cmake_build" --output-on-failure -j"$(nproc)"

# Every guest hook is exported from libuc2rt.so with C linkage (no mangled
# uc2_ symbols); the test-only builders never appear in it.
dsyms="$(nm -D --defined-only "$cmake_build/libuc2rt.so")"
for h in uc2_mem uc2_call_indirect uc2_jump_indirect uc2_kernel_call uc2_unimpl uc2_privileged \
         uc2_port_in uc2_port_out uc2_store_table uc2_interrupt uc2_cpuid uc2_rdtsc \
         uc2_ret_mismatch uc2_hle uc2_set_if uc2_safepoint uc2_mmio_write; do
  grep -qE " [TB] $h$" <<<"$dsyms" || { echo "hook $h not exported with C linkage from libuc2rt.so" >&2; echo "FAIL"; exit 1; }
done
if grep -qE '_Z.*uc2_|uc2fs_|uc2xbe_|rust_' <<<"$dsyms"; then
  echo "libuc2rt.so exports mangled hooks, Rust symbols or test-only builders:" >&2
  grep -E '_Z.*uc2_|uc2fs_|uc2xbe_|rust_' <<<"$dsyms" >&2
  echo "FAIL"; exit 1
fi
echo "PASS"
