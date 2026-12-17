# Third-party notices

## LLVM (clang and lld), in the AppImage's bundled toolchain

The AppImage carries clang 18.1.8 and lld (`usr/lib/uc2-toolchain/bin`), built
unmodified from the LLVM project's release source
[llvm-project-18.1.8.src.tar.xz](https://github.com/llvm/llvm-project/releases/tag/llvmorg-18.1.8)
(sha256 `0b58557a6d32ceee97c8d533a59b9212d87e0fc4d2833924eb6c611247db2f2a`)
by `packaging/build-toolchain.sh`, together with clang's own header files
(`lib/clang/18/include`). They are licensed under the Apache License 2.0 with
LLVM Exceptions; the notice is shipped as
`usr/lib/uc2-toolchain/licenses/LLVM-LICENSE.TXT`. The executables link
libstdc++ and libgcc statically (GPL-3.0-or-later with the GCC Runtime Library
Exception).

## glibc headers, in the AppImage's bundled toolchain

`usr/lib/uc2-toolchain/sysroot/usr/include` holds copies of the GNU C Library
header files (string.h, setjmp.h, stdlib.h and the headers they include) from
the build system's glibc development package (Ubuntu 22.04, glibc 2.35), so
the game can be compiled where the system has none. They are licensed under
the GNU Lesser General Public License 2.1 or later (some under additional
permissive terms, see each file); the notice and the license text are in
`usr/lib/uc2-toolchain/licenses/`. The sources are those of Ubuntu's `glibc`
source package (https://packages.ubuntu.com/source/jammy/glibc). The AppImage
contains no glibc library: `sysroot/lib/libc.so.6` is a stub written for this
project that only names the symbols the game imports.

## uc2-recomp

The widescreen (Hor+) and boot-wait hooks in `runtime/src/hle/widescreen.cpp`
were ported from [uc2-recomp](https://github.com/ClydeyEXE/uc2-recomp)
(see `docs/notes/m5-widescreen.md`), used under its MIT license:

```text
MIT License

Copyright (c) 2026 ClydeyEXE

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

```
