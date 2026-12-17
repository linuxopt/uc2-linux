#!/usr/bin/env bash
# Builds the C toolchain the AppImage carries, so the launcher can build the
# game on a system without a compiler (SteamOS: no compiler, read-only root).
#
#   packaging/build-toolchain.sh <llvm-project source tarball> <work dir>
#
# Leaves <work dir>/uc2-toolchain/ (the layout is documented in
# docs/notes/m5-launcher-build.md):
#   bin/clang, bin/ld.lld, lib/libLLVM*,  clang 18 + lld, X86 only, sharing two
#   lib/libclang-cpp*                     libraries (nothing needed but glibc)
#   lib/clang/18/include/                 clang's own headers (stdint.h, SSE, ...)
#   sysroot/usr/include/                  the glibc headers the lifted C needs
#   sysroot/lib/libc.so.6                 a stub exporting only the symbols the
#                                         game imports, so linking needs no libc
#                                         development files
#   licenses/, VERSION                    notices; the toolchain's identity
#
# The LLVM build (about 25 minutes on 16 cores) is cached in <work dir>/llvm
# and repeated only when the tarball or the configuration here changes; the
# sysroot is made again every time (it follows runtime/include/uc2rt/guest.h).
set -euo pipefail

here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
repo=$(dirname "$here")
[ $# -eq 2 ] || { echo "usage: $0 <llvm-project-N.src.tar.xz> <work dir>" >&2; exit 2; }
tarball=$(readlink -f -- "$1")
work=$(mkdir -p "$2" && cd "$2" && pwd)
[ -f "$tarball" ] || { echo "no LLVM source at $tarball" >&2; exit 2; }
for t in clang cmake ninja; do command -v "$t" >/dev/null || { echo "error: $t not found (the build container has it)" >&2; exit 1; }; done

target=x86_64-unknown-linux-gnu
# The cmake options are part of the cache key below.
llvm_opts=(
    -DCMAKE_BUILD_TYPE=MinSizeRel   # the AppImage's size matters, the compiler's speed hardly (the game builds in 30 s)
    -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
    -DLLVM_ENABLE_PROJECTS='clang;lld'
    -DLLVM_TARGETS_TO_BUILD=X86
    -DLLVM_DEFAULT_TARGET_TRIPLE=$target
    -DLLVM_ENABLE_ASSERTIONS=OFF
    # Nothing but glibc at run time: no zlib/zstd/xml2/libedit/terminfo, and
    # libstdc++ and libgcc inside the executables (the player's system may
    # have none of them, or other versions).
    -DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF -DLLVM_ENABLE_LIBXML2=OFF
    -DLLVM_ENABLE_TERMINFO=OFF -DLLVM_ENABLE_LIBEDIT=OFF -DLLVM_ENABLE_LIBPFM=OFF
    -DLLVM_STATIC_LINK_CXX_STDLIB=ON
    # clang and lld share libLLVM (and clang its libclang-cpp) instead of each
    # carrying a copy: bin/ and lib/ find them as siblings.
    -DLLVM_LINK_LLVM_DYLIB=ON -DCLANG_LINK_CLANG_DYLIB=ON
    -DCMAKE_EXE_LINKER_FLAGS='-static-libgcc' -DCMAKE_SHARED_LINKER_FLAGS='-static-libgcc'
    -DLLVM_ENABLE_PLUGINS=OFF -DCLANG_PLUGIN_SUPPORT=OFF
    -DCLANG_ENABLE_ARCMT=OFF -DCLANG_ENABLE_STATIC_ANALYZER=OFF
    -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF
    -DLLVM_INCLUDE_DOCS=OFF -DCLANG_INCLUDE_TESTS=OFF -DCLANG_INCLUDE_DOCS=OFF
    -DLLVM_ENABLE_BINDINGS=OFF -DLLVM_PARALLEL_LINK_JOBS=2
)
key=$( { sha256sum < "$tarball"; printf '%s\n' "${llvm_opts[@]}"; clang --version | head -1; } | sha256sum | cut -c1-16)

# --- 1. clang and lld (cached) ----------------------------------------------------------
llvm=$work/llvm
if [ "$(cat "$llvm/key" 2>/dev/null || true)" != "$key" ]; then
    echo ">> building clang + lld from $(basename "$tarball") (once; about 25 minutes)"
    # A build that failed or was interrupted resumes where it was.
    if [ "$(cat "$llvm/partial" 2>/dev/null || true)" != "$key" ]; then
        rm -rf "$llvm" && mkdir -p "$llvm/src"
        # libunwind/include: lld's Mach-O linker includes a header from it.
        tar -xf "$tarball" -C "$llvm/src" --strip-components=1 \
            --wildcards '*/llvm/*' '*/clang/*' '*/lld/*' '*/cmake/*' '*/third-party/*' '*/libunwind/include/*'
        cmake -S "$llvm/src/llvm" -B "$llvm/build" -G Ninja "${llvm_opts[@]}" >"$llvm/configure.log" 2>&1 \
            || { tail -30 "$llvm/configure.log" >&2; exit 1; }
        echo "$key" > "$llvm/partial"
    fi
    cmake --build "$llvm/build" --target clang lld clang-resource-headers -j "$(nproc)"
    rm -rf "$llvm/out" && mkdir -p "$llvm/out/bin" "$llvm/out/lib/clang" "$llvm/out/licenses"
    strip -o "$llvm/out/bin/clang" "$llvm/build/bin/clang"
    strip -o "$llvm/out/bin/ld.lld" "$llvm/build/bin/lld"   # lld picks its flavour from this name
    for l in "$llvm"/build/lib/libLLVM*.so.* "$llvm"/build/lib/libclang-cpp.so.*; do
        [ -L "$l" ] && continue
        strip -o "$llvm/out/lib/$(basename "$l")" "$l"
    done
    # The sonames the executables ask for, found next to them wherever the toolchain is.
    for l in "$llvm"/build/lib/libLLVM*.so.* "$llvm"/build/lib/libclang-cpp.so.*; do
        [ -L "$l" ] && cp -P "$l" "$llvm/out/lib/"
    done
    patchelf --set-rpath '$ORIGIN/../lib' "$llvm/out/bin/clang" "$llvm/out/bin/ld.lld"
    find "$llvm/out/lib" -maxdepth 1 -type f -name 'lib*.so*' -exec patchelf --set-rpath '$ORIGIN' {} +
    cp -r "$llvm/build/lib/clang/"* "$llvm/out/lib/clang/"
    cp "$llvm/src/llvm/LICENSE.TXT" "$llvm/out/licenses/LLVM-LICENSE.TXT"
    "$llvm/out/bin/clang" --version | sed -n 1p > "$llvm/out/version"
    rm -rf "$llvm/build" "$llvm/src"
    echo "$key" > "$llvm/key"
fi

# --- 2. the sysroot ----------------------------------------------------------------------
# The lifted C includes only <uc2rt/guest.h>; whatever it (and clang's own
# headers) pull from the system, found with the compiler itself, is copied
# into the sysroot. The AppImage then compiles with -nostdinc and finds the
# C library headers nowhere else.
tc=$work/uc2-toolchain
rm -rf "$tc" && mkdir -p "$tc"
cp -r "$llvm/out/bin" "$llvm/out/lib" "$llvm/out/licenses" "$tc/"
clang_bin=$tc/bin/clang
# clang's headers for targets and languages this toolchain cannot compile for.
(cd "$tc/lib/clang"/*/include && rm -rf -- *_wrappers arm_* arm64intr.h armintr.h __clang_cuda_* __clang_hip_* \
    altivec.h htmintrin.h htmxlintrin.h vecintrin.h riscv_* hexagon_* hvx_* msa.h opencl-c* spirv* \
    ptrauth.h hlsl* 2>/dev/null; true)
res=$("$clang_bin" -print-resource-dir)
inc=$tc/sysroot/usr/include
mkdir -p "$inc" "$tc/sysroot/lib"

probe=$work/probe.c
printf '#include <uc2rt/guest.h>\n' > "$probe"
# The system's include directories, as this clang searches them.
mapfile -t dirs < <("$clang_bin" -E -v -x c /dev/null 2>&1 >/dev/null |
    sed -n '/^#include <...> search starts here:/,/^End of search list/p' | sed -n 's/^ //p' |
    while read -r d; do d=$(readlink -f "$d") && [ "$d" != "$(readlink -f "$res")/include" ] && echo "$d"; done)
[ ${#dirs[@]} -gt 0 ] || { echo "error: no system include directory found" >&2; exit 1; }
for std in "-std=c11 -O0" "-std=c11 -O2" "-std=gnu17 -O2"; do   # -O2 enables the headers' inline variants
    "$clang_bin" $std -I"$repo/runtime/include" -M "$probe" | tr -d '\\' | tr ' ' '\n' | grep '^/' || true
done | sort -u | while read -r h; do
    h=$(readlink -f "$h")
    case "$h" in "$res"/*|"$repo"/runtime/include/*|"$(readlink -f "$probe")") continue ;; esac
    best=
    for d in "${dirs[@]}"; do
        case "$h" in "$d"/*) [ ${#d} -gt ${#best} ] && best=$d ;; esac
    done
    [ -n "$best" ] || { echo "error: $h is in no system include directory" >&2; exit 1; }
    rel=${h#"$best"/}
    mkdir -p "$inc/$(dirname "$rel")"
    cp -- "$h" "$inc/$rel"
done
n=$(find "$inc" -type f | wc -l)
[ "$n" -gt 0 ] || { echo "error: no C library headers collected" >&2; exit 1; }

# The C library's copyright notice (the headers are LGPL-2.1-or-later, see
# THIRD_PARTY_NOTICES.md).
for f in /usr/share/doc/libc6-dev/copyright /usr/share/licenses/glibc/COPYING.LIB /usr/share/licenses/glibc/LICENSES; do
    [ -f "$f" ] && { cp -- "$f" "$tc/licenses/glibc-$(basename "$f")"; break; }
done
for f in /usr/share/common-licenses/LGPL-2.1; do
    [ -f "$f" ] && cp -- "$f" "$tc/licenses/LGPL-2.1.txt"
done

# --- 3. the stub C library ---------------------------------------------------------------
# A shared library named libc.so.6 that defines the functions the generated
# code (and clang's libcalls) can import, under glibc's version names. Linking
# the game against it records the same imports a link against glibc does,
# which the player's glibc resolves at run time; the stub itself is never
# loaded.
funcs=(memmove memset memcmp bcmp memchr strlen _setjmp setjmp __sigsetjmp longjmp _longjmp siglongjmp abort)
{
    echo '.section .note.GNU-stack,"",@progbits'
    echo '.text'
    for f in "${funcs[@]}" memcpy; do printf '.globl %s\n.type %s,@function\n%s:\n\tret\n' "$f" "$f" "$f"; done
} > "$work/libc-stub.s"
{
    echo "GLIBC_2.2.5 { global: $(printf '%s; ' "${funcs[@]}") local: *; };"
    echo 'GLIBC_2.14 { global: memcpy; } GLIBC_2.2.5;'
} > "$work/libc-stub.map"
"$clang_bin" --target=$target -nostdlib -shared -fuse-ld=lld -Wl,--version-script="$work/libc-stub.map" \
    -Wl,-soname,libc.so.6 -Wl,-z,norelro "$work/libc-stub.s" -o "$tc/sysroot/lib/libc.so.6"
strip --strip-unneeded "$tc/sysroot/lib/libc.so.6"

# --- 4. identity, then a self-test with the launcher's own flags --------------------------
{
    echo "$(cat "$llvm/out/version")"
    echo "llvm-project source sha256 $(sha256sum < "$tarball" | cut -d' ' -f1)"
    echo "build $key"
    echo "C library headers: $(find "$inc" -type f -print0 | sort -z | xargs -0 cat | sha256sum | cut -d' ' -f1)"
} > "$tc/VERSION"

cat > "$work/selftest.c" <<'EOF'
#include <uc2rt/guest.h>
#include <string.h>
int selftest(char *dst, const char *src, unsigned long n) {
    jmp_buf jb;
    if (_setjmp(jb)) return 1;
    memmove(dst, src, n);
    memset(dst, 0, 1);
    return memcpy(dst, src, n) == dst;
}
EOF
# The flags as GameBuilder passes them for the bundled toolchain.
cc=("$clang_bin" --target=$target -nostdinc -isystem "$res/include" -isystem "$inc")
"${cc[@]}" -std=c11 -O2 -fPIC -fno-strict-aliasing -fwrapv -ffp-model=strict -mno-red-zone \
    -I"$repo/runtime/include" -c "$work/selftest.c" -o "$work/selftest.o"
"$clang_bin" --target=$target -nostdlib -fuse-ld=lld -shared -Wl,--no-undefined "$work/selftest.o" \
    "$tc/sysroot/lib/libc.so.6" -o "$work/selftest.so"
imports=$(objdump -T "$work/selftest.so" | awk '/\*UND\*/ {print $(NF-1) "@" $NF}' | tr '\n' ' ')
echo ">> toolchain self-test linked; imports: $imports"
rm -f "$work/selftest.o" "$work/selftest.so"
echo ">> toolchain at $tc ($(du -sh "$tc" | cut -f1), $n headers)"
