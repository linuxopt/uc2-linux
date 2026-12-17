# Building the game from the launcher

The AppImage ships no game code: each player's launcher builds it from their
own disc image (launcher/src/GameBuilder.cpp), the same three steps as
scripts/build-game.sh:

1. `xrecomp lift ISO -o <data>/game/gen --check-ret [--hints <data>/build/hints.txt]`
2. compile `gen/shard_*.c` and `gen/functions.c` in parallel (one job per
   CPU) with the flags from `gen/cflags.txt`, `-O2`, and `-I<include>`;
3. link `-shared -Wl,--no-undefined ... -luc2rt -Wl,-rpath,$ORIGIN` into
   `<data>/game/uc2_game.so` (written to a temporary name, then renamed).

The lifted C and the objects are deleted afterwards; `<data>/game/build.log`
keeps the commands and compiler output.

## The compiler

`UC2_CC` (explicit override), else the AppImage's bundled toolchain, else
`clang`, else `gcc` from PATH; with none of them, the Play tab says to
install clang or gcc. The bundled toolchain (R64) exists because SteamOS has
no compiler and a read-only root. It lives in `usr/lib/uc2-toolchain`, not
`usr/bin`, so it does not shadow the player's own tools:

| path | what |
|---|---|
| bin/clang, bin/ld.lld, lib/libLLVM.so.18.1, lib/libclang-cpp.so.18.1 | clang 18.1.8 and lld, built from the LLVM source for X86 only, sharing the two libraries (rpath `$ORIGIN/../lib`); they need nothing but glibc (no zlib, libxml2, libicu; libstdc++ and libgcc are linked in) |
| lib/clang/18/include | clang's own headers (stdint.h, stddef.h, the SSE intrinsics) |
| sysroot/usr/include | the glibc headers `uc2rt/guest.h` pulls in (string.h, setjmp.h, stdlib.h via clang's mm_malloc.h, and what they include), found with `clang -M` at packaging time |
| sysroot/lib/libc.so.6 | a stub with the symbols the game can import (memcpy, memmove, memset, memcmp, bcmp, memchr, strlen, the setjmp family, abort) under glibc's version names |
| VERSION, licenses/ | the toolchain's identity; LLVM's and glibc's notices |

GameBuilder passes the lift's flags unchanged (so the generated code is
compiled exactly as with a system clang), plus `--target=x86_64-unknown-linux-gnu`,
and for compiling `-nostdinc -isystem <resource>/include -isystem <sysroot>/usr/include`.
Linking is `-nostdlib -fuse-ld=lld ... <sysroot>/lib/libc.so.6`, so nothing
comes from the host: no compiler, no libc headers, no `libc.so` linker script,
no crt objects. `-ffreestanding` is not used: it would change how clang treats
memcpy and friends. The stub is only linked against and never loaded; the built
`uc2_game.so` imports memcpy@GLIBC_2.14, memmove, memset and _setjmp from the
player's glibc at run time, like a build against the real one (it does not
import `__cxa_finalize`, which only the C runtime's start files add).

Why a source build rather than Ubuntu's clang 18 packages: those need
libLLVM (118 MB), libclang-cpp (63 MB) and libicu (31 MB), 47 MB compressed
by xz; the bundle would have doubled the AppImage. `packaging/build-toolchain.sh`
builds clang and lld from the pinned source tarball (`tools.lock`; X86 only,
MinSizeRel, the compiler's own speed hardly matters) in the build container,
about 25 minutes once, cached in `$UC2_BUILD_DIR/toolchain`, and ends
with a self-test that compiles and links with the launcher's flags using
nothing from the system. `UC2_NO_TOOLCHAIN=1` leaves it out of an AppImage
for quick builds. `packaging/test-appimage-toolchain.sh` proves the whole
thing on a system with no compiler (Arch, Ubuntu 22.04): it runs the launcher's
own build headless (`UC2_LAUNCHER_BUILD_ISO=<disc>`, offscreen).

The stamp includes the toolchain's `VERSION`, so a new toolchain builds the
game again. For gcc, `-ffp-model=strict` becomes
`-ffp-contract=off -frounding-math` (the same intent: no contraction, no
value-changing FP optimisation). A gcc 16 build of the whole game, made by
GameBuilder with the AppImage's tools, compiled with no warnings in about
80 s and played a CTF match (Tomb of the Emperors, as Merc Anubis) with no
runtime errors (2026-11-16).

Size: the AppImage grew from 47.5 MB to 78.1 MB (the toolchain is 100 MB
unpacked: libLLVM 48 MB, libclang-cpp 48 MB, lld and clang 4 MB, headers 1 MB;
about 23 MB under xz, 30.6 MB in the AppImage's squashfs). A static clang and
lld (each with its own copy of LLVM) were 126 MB unpacked, 76 MB in the
AppImage (93.0 MB) when first tried; sharing the libraries and building for size saved 15 MB.

Checked 2026-12-16 with `packaging/test-appimage-toolchain.sh`, in
`archlinux:latest` (no compiler, binutils removed, `/usr/include` and the
libc development files deleted) and `ubuntu:22.04`: the launcher's own build
of the disc (xrecomp lift, 268 shards compiled, linked) took 31 s on 16 CPUs;
`uc2-run --info` loads the library (13388 functions, ABI 5); the library
imports memcpy@GLIBC_2.14, memmove, memset and _setjmp from libc, as a
system-clang build does. Object code of shards compiled by the bundled clang
and by Ubuntu's clang 18.1.8 with the system headers is byte-identical; the
library of each starts the game the same way (UC2_HEADLESS, to the first
hints-loop stop).

## When the game is built again

`<data>/game/build-stamp` holds a SHA-256 of what the library was built
with: xrecomp, the profiles, the runtime's `uc2rt/guest.h` and the hints
file. The Play tab offers "Build the game" whenever it differs:

- after an update of the AppImage that changes the recompiler, a profile
  (new HLE replacements such as HasContent) or the guest ABI;
- after the runtime recorded a new entry point in hints.txt while playing
  (the launcher re-checks when the game exits).

`UC2_GAME_LIB` (a library built outside the launcher, for development)
turns this off: the launcher then only checks that the file exists.

## Layout the launcher expects (AppImage)

| what | path | override |
|---|---|---|
| recompiler | usr/bin/xrecomp | UC2_XRECOMP |
| runtime | usr/bin/uc2-run | UC2_RUN |
| runtime library | usr/lib/libuc2rt.so | UC2_RUNTIME_LIB |
| guest header | usr/include/uc2rt/guest.h | UC2_INCLUDE (the directory above uc2rt) |
| profiles | usr/share/uc2-native/profiles | UC2_PROFILES |
| C toolchain | usr/lib/uc2-toolchain | UC2_TOOLCHAIN |
