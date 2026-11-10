# UC2 Native M2: Runtime and Boot — Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** A native runtime (`libuc2rt.so` + `uc2-run`) that loads the recompiled game, replaces the Xbox kernel, and boots UC2 from the user's disc through kernel init, threads and file I/O, up to the point where the game's Direct3D asks the kernel for a display mode.

**Architecture:** `libuc2rt.so` (C++20) implements every hook in `guest.h` plus the kernel exports UC2 imports. `uc2_game.so` is the recompiled game, built locally by `scripts/build-game.sh` and linked against `libuc2rt.so`. `uc2-run` dlopens it and boots the XBE. Guest RAM is a 64 MiB memfd: guest virtual pages are aliases of its physical pages, as on the Xbox. Guest threads are host threads, but only one runs at a time. They pass a single CPU token, and a timer preempts the running thread, as on the Xbox's single core. The disc is read through a small Rust FFI over the existing `xdvdfs`/`xbe` crates, so disc parsing stays single-sourced.

**Tech Stack:** C++20 via clang 23, CMake ≥ 3.21, Catch2 v3.7.1 (FetchContent), toml++ v3.4.0 (already used), Rust 1.99 (`staticlib` crate with a hand-written C header), POSIX (memfd_create, mmap, pthreads, futex, timer_create, sigaction, dladdr).

**Spec:** `docs/superpowers/specs/2026-11-09-uc2-native-design.md`

## Scope

In:
- Spec §11 M2 ("runtime boots: kernel init, threads, file I/O").
- §4.2: guest memory, kernel HLE, filesystem, crash handling.
- §4.1: the hints-file miss path and the HLE override mechanism.
- §5: the cache key component "runtime ABI version".
- The M2 obligations in `docs/notes/m1-results.md`.

Moved out:
- **First frame moves to M3.** The spec lists it under M2. It needs a decision on how the D3D section is replaced, and that decision belongs with M3's renderer (see "M3 decision" at the end).
- **The M2 exit point is the guest's first call to `AvSetDisplayMode`** (kernel ordinal 3). D3D's device creation makes this call right before it would program the GPU, so the boot is complete up to the renderer.

Deferred, explicitly:
- Window, Vulkan and SDL3: M3/M4.
- Audio: M5.
- Settings TOML read by the runtime: M6. M2 takes CLI flags.
- Bundled clang and the launcher's recompile-on-first-run flow: M9, per the spec's packaging milestone. M2 uses the system clang through `scripts/build-game.sh`.
- Full C++ exception and SEH unwinding. M2 reports and aborts. Design notes go in Task 8.

## Global Constraints

- **No game data, ever.** Nothing from the disc is ever committed: no code, no data, no generated C, no extracted files. Disc-dependent tests read `UC2_ISO` at run time and are skipped when it is unset.
- **Reference disc:**
  - ISO SHA-1 `3CA8B220D516AD8023BFB45A456F7CF7309D3474`
  - `default.xbe` SHA-1 `1f6e3417b6a912b5d3503593fd54d9b7a92c4bd0`
  - base `0x10000`, entry `0x26867f`, kernel thunk table `0x39d460`, 156 kernel imports, title ID `0x4D570021`
- **Runtime language:** C++20 (`-std=c++20 -Wall -Wextra -Werror`), compiled with clang. All hooks keep C linkage exactly as `guest.h` declares them.
- **Generated C flags** stay single-sourced in `xrecomp::GENERATED_C_FLAGS` (`cflags.txt` in the output dir).
- **Build directories:** `${UC2_BUILD_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/uc2-native-build}/<name>`, never inside the repo, because the checkout path has parentheses and commas (R11).
- **User data root:** `--data-dir`, default `~/.local/share/uc2-native/`.
  - `override/` holds the D: override layer.
  - `saves/E`, `saves/T`, `saves/U` and `saves/Z` hold the writable drives.
  - `build/hints.txt` holds the hints file.
  - `crash/` holds crash reports.
  - `logs/uc2-run.log` holds the run log.

  Nothing is written next to the ISO or inside the AppImage.
- **No silent failures (spec §5).**
  - An unimplemented kernel export, a missing HLE registration, an indirect-call miss, a guest crash or a hang ends the run with exit code ≠ 0.
  - It also writes a readable report that names the export, address or function.
  - A handler never "returns success" without the export's semantics. The one exception is the documented "no such device" answers in Task 9.
- **ABI version:** `UC2RT_ABI_VERSION` in `guest.h` becomes `2` in Task 1, since Task 1 adds hooks. It is bumped on every later hook change. The Rust const in `xrecomp` and its tie-in test (from the final M1 fix wave) move with it.
- **Paths everywhere** (ISO, data dir, build dir) may contain spaces, commas and parentheses. Never build a shell string from them.

## Review Focus

1. **Game paths in any case, with either separator, with `.`/`..` segments, or with trailing spaces** (`D:\SYSTEM\..\System\Default.ini`, `d:/system/default.ini`) must resolve the way the Xbox kernel resolves them: case-insensitively, after normalisation, with the override layer winning. Test added in Task 6.
2. **A guest thread blocking in a wait while others are runnable** must give up the CPU token, so the others run. A guest thread spinning on memory with no kernel calls must still be preempted. Tests added in Task 4 and Task 5.
3. **Preemption arriving while a guest thread is inside runtime code** (holding `malloc` or a runtime lock) must not deadlock. The yield is deferred to the hook exit. Stress test added in Task 4.
4. **A crash inside runtime C++ code, not guest code, or a second fault while writing a report**, must still produce one report and exit. It must not recurse or hang. Test added in Task 9.
5. **Data and ISO paths with spaces, commas and parentheses**, like the reference disc's own filename, must work end to end through `uc2-run` and `scripts/build-game.sh`. Tests added in Task 1 and Task 9.

---

### Task 1: Runtime skeleton, disc FFI, and game build

**Files:**
- Create:
  - `crates/uc2fs-ffi/{Cargo.toml,src/lib.rs}`: a `staticlib`, depending on `xdvdfs` and `xbe`.
  - `runtime/include/uc2rt/uc2fs.h`
  - `runtime/CMakeLists.txt`
  - `runtime/src/{main.cpp,log.cpp,log.h,game.cpp,game.h,hooks.cpp}`
  - `runtime/tests/CMakeLists.txt`
  - `runtime/tests/test_uc2fs.cpp`
  - `scripts/build-game.sh`
- Modify:
  - `Cargo.toml` (workspace member)
  - `runtime/include/uc2rt/guest.h`: add `uc2_hle` and `uc2_set_if` hooks; `UC2RT_ABI_VERSION 2`.
  - the xrecomp ABI-version const and its test
  - `runtime/tests/run.sh`: also run ctest.

**Interfaces:**
- Consumes:
  - `xdvdfs` (open ISO, XISO or folder; case-insensitive lookup)
  - `xbe::Xbe` (fields `base entry kernel_thunk tls cert sections kernel_imports`, plus `read_va`)
  - `emit` output dir layout: `shard_NNNN.c`, `functions.c`, `cflags.txt`, `report.json`
- Produces:
  - `uc2fs.h`, a C ABI, all functions `noexcept`-safe:
    - `Uc2Disc *uc2fs_open(const char *path, char *err, size_t errlen)`
    - `void uc2fs_close(Uc2Disc *)`
    - `int uc2fs_stat(Uc2Disc *, const char *path, Uc2FsStat *out)`. Returns 0, or `-ENOENT`/`-ENOTDIR`. `Uc2FsStat{uint64_t size; uint32_t attrs; uint8_t is_dir;}`.
    - `int64_t uc2fs_read(Uc2Disc *, const char *path, uint64_t off, void *buf, uint64_t len)`
    - `int uc2fs_list(Uc2Disc *, const char *dir, int (*cb)(void *user, const char *name, const Uc2FsStat *), void *user)`
    - `Uc2Xbe *uc2xbe_load(Uc2Disc *, char *err, size_t errlen)` and `void uc2xbe_free(Uc2Xbe *)`
    - `void uc2xbe_info(const Uc2Xbe *, Uc2XbeInfo *)`. `Uc2XbeInfo{uint32_t base, entry, kernel_thunk, tls, stack_commit, image_size, title_id, n_sections, n_imports;}`. `stack_commit` is the XBE header's default stack commit size; add the field to `xbe::Xbe` if it is missing.
    - `int uc2xbe_section(const Uc2Xbe *, uint32_t i, Uc2XbeSection *)`. `Uc2XbeSection{char name[16]; uint32_t va, vsize; const uint8_t *raw; uint32_t raw_size;}`.
    - `const uint8_t *uc2xbe_image(const Uc2Xbe *, uint32_t *len)`: the flat image starting at `base`, with headers and zero fill.
    - `uint32_t uc2xbe_import(const Uc2Xbe *, uint32_t i)`
    - `Uc2XbeTls{uint32_t raw_start, raw_end, index_addr, callbacks, zero_fill;}` via `int uc2xbe_tls(const Uc2Xbe *, Uc2XbeTls *)`, read from the TLS directory at `tls`.
  - Paths use `/` or `\`, are relative to the disc root, and are case-insensitive.
  - `guest.h`:
    - `void uc2_hle(GuestContext *c, uint32_t addr, const char *name);`
    - `void uc2_set_if(GuestContext *c, uint32_t addr, uint32_t on);`
    - `extern const struct uc2_func_entry uc2_func_table[]; extern const uint32_t uc2_func_count;` These already exist; keep them.
  - `libuc2rt.so` defines `uc2_mem` and every hook.
  - `log.h` provides `uc2rt::log(fmt, …)`, which writes the run log, and `[[noreturn]] uc2rt::fatal(int exit_code, const std::string &msg)`. `fatal` is the interim reporter: it writes the message to stderr and to the log, then exits with `exit_code`. Task 9 extends it into full reports.
  - `uc2-run --iso PATH --game PATH [--data-dir DIR] [--stop-at display-mode] [--info] [--log FILE]`
  - `scripts/build-game.sh ISO OUTDIR` writes `OUTDIR/uc2_game.so`:
    - It runs `xrecomp lift ISO -o OUTDIR/gen --check-ret`.
    - It compiles shards in parallel with the `cflags.txt` flags.
    - It links `-shared -Wl,--no-undefined` against `libuc2rt.so`, with the runtime build dir as `-L`, plus `-Wl,-rpath,$ORIGIN`, and copies `libuc2rt.so` next to the game.

- [ ] **Step 1: Write failing tests.**
  - Rust unit tests in `uc2fs-ffi`, using the `xdvdfs` `testimg` builder:
    - stat, read and list through the C ABI functions;
    - case-insensitive lookup;
    - a missing path gives `-ENOENT`;
    - `uc2fs_open` on a random file returns NULL with a non-empty `err`.
  - `runtime/tests/test_uc2fs.cpp`, a Catch2 case that links the staticlib. It covers the same open, read and stat calls on a test image written to a temp dir whose name contains `a b,(c)`.
- [ ] **Step 2: Implement the FFI crate and header.**
  - Catch panics at the boundary (`catch_unwind`) and turn them into error returns.
  - Every pointer argument is checked for NULL.
- [ ] **Step 3: Write the CMake project.**
  - `uc2rt` is a SHARED library. Add `-fvisibility=default` on the hook translation unit only. Link the Rust staticlib built by cargo through `add_custom_command`, with output under the R11 build dir.
  - Add the `uc2-run` executable and the Catch2 tests.
  - `hooks.cpp` defines every `guest.h` hook as an aborting placeholder that reports the hook name. Later tasks replace them.
- [ ] **Step 4: Write `uc2-run --info`.** It dlopens `--game`, dlsyms `uc2_func_table` and `uc2_func_count`, and prints `functions=<n> abi=<UC2RT_ABI_VERSION>`.
- [ ] **Step 5: Write `scripts/build-game.sh`.** Use `set -euo pipefail`, quote everything, and use `nproc` jobs.
- [ ] **Step 6: Run.**
  - `runtime/tests/run.sh`: expect PASS, including ctest.
  - `cargo test --workspace --release`: expect PASS.
  - Gated, with `UC2_ISO` set: `scripts/build-game.sh "$UC2_ISO" "$B/game"`, then `uc2-run --game "$B/game/uc2_game.so" --iso "$UC2_ISO" --info`. Expect `functions=13017 abi=2`.
- [ ] **Step 7: Commit.** Message: `feat(runtime): skeleton, disc FFI and local game build`.

### Task 2: Guest memory

**Files:**
- Create:
  - `runtime/src/mem/{guest_memory.h,guest_memory.cpp,phys_alloc.h,phys_alloc.cpp,xbe_loader.h,xbe_loader.cpp}`
  - `runtime/tests/test_memory.cpp`

**Interfaces:**
- Consumes:
  - `uc2xbe_*` (Task 1)
  - `uc2_mem` (Task 1)
- Produces, in namespace `uc2rt::mem`:
  - `bool init(uint32_t phys_bytes = 64u << 20)`. It reserves 4 GiB `PROT_NONE` at `uc2_mem` and creates the memfd.
  - `void map(uint32_t va, uint32_t pa, uint32_t len, int prot)`. Page-granular `MAP_FIXED|MAP_SHARED` aliases of memfd pages.
  - `void unmap(uint32_t va, uint32_t len)`
  - `uint32_t va_to_pa(uint32_t va)`. Returns `0xFFFFFFFF` when unmapped.
  - `class PhysAlloc { uint32_t alloc(uint32_t bytes, uint32_t lo, uint32_t hi, uint32_t align); void free(uint32_t pa); uint32_t size_of(uint32_t pa) const; uint32_t free_bytes() const; }`. All values are page-rounded. `alloc` returns `0xFFFFFFFF` on failure.
  - `class VirtAlloc { uint32_t reserve(uint32_t hint, uint32_t bytes, uint32_t align); bool commit(uint32_t va, uint32_t bytes, int prot); bool decommit(...); bool release(uint32_t va); }`. It covers the user range `[0x00010000, 0x80000000)`, and committed pages take physical pages from `PhysAlloc`.
  - Constants:
    - `KERNEL_WINDOW = 0x80000000`: all physical RAM is mapped at `KERNEL_WINDOW + pa`, as on the Xbox.
    - MMIO scratch ranges, mapped RW anonymous (not memfd) and named in the log:
      - NV2A `0xFD000000`, 16 MiB
      - APU `0xFE800000`, 512 KiB
      - `0xFEC00000`, 4 KiB
      - USB `0xFED00000`, 4 KiB
      - NIC `0xFEF00000`, 4 KiB
  - `uint32_t load_xbe(const Uc2Xbe *, PhysAlloc &)`. It maps the image from `base`, header plus sections, with physical pages taken low first. It returns the image's end VA.

- [ ] **Step 1: Write failing tests**, each a `TEST_CASE` named in the plan:
  - `alias`: a write through a user VA is visible at `KERNEL_WINDOW + va_to_pa(va)`.
  - `contiguous`: `alloc(3 pages, lo=0x1000000, hi=0x2000000, align=0x10000)` returns a page-aligned PA inside the range, aligned to 64 KiB. A second allocation does not overlap it. `free` then re-allocation reuses the space.
  - `exhaustion`: allocating more than the free bytes returns `0xFFFFFFFF` and leaves `free_bytes` unchanged.
  - `unmapped_faults`: reading an unmapped guest VA in a forked child gets SIGSEGV.
  - `load_xbe` on a synthetic XBE built in the test: the bytes at each section VA equal the raw data, and the tail is zero-filled. The synthetic XBE comes from the `xbe` crate's `testxbe` builder, called through a tiny test-only FFI export `uc2xbe_test_build` behind a cargo feature.
- [ ] **Step 2: Implement.** `mmap` failures go through `uc2rt::fatal(...)` with errno, using `log.h` from Task 1.
- [ ] **Step 3: Run** `runtime/tests/run.sh`. Expect PASS.
- [ ] **Step 4: Commit.** Message: `feat(runtime): guest memory with physical aliasing and XBE loader`.

### Task 3: Kernel export table, dispatch, and indirect calls

**Files:**
- Create:
  - `runtime/src/kernel/exports.inc`
  - `runtime/src/kernel/{dispatch.h,dispatch.cpp,data_exports.cpp}`
  - `runtime/src/cpu/{indirect.cpp,fpu_guard.h}`
  - `runtime/tests/test_dispatch.cpp`
  - `docs/notes/m2-kernel-imports.md`
- Modify: `runtime/src/hooks.cpp`.

**Interfaces:**
- Consumes: `uc2_func_table` (sorted by guest address), `mem::*` (Task 2).
- Produces:
  - `exports.inc` is an X-macro covering **every** xboxkrnl export ordinal 1–378, authored in this repo from public documentation of the Xbox kernel's export list. Entries:
    - `KFN(ord, Name, CONV, nargs)`, where `CONV ∈ {STD, FAST, CDECL}` and `nargs` counts 32-bit argument slots;
    - `KDATA(ord, Name, bytes)`.
  - Handlers are registered with `UC2_KERNEL(Name) { ... }`. The macro defines `uint64_t k_Name(GuestContext &c, const uc2rt::KArgs &a)` and registers it by name at static-init time. `KArgs::operator[](i)` reads argument `i` per the convention: FAST takes ECX and EDX first, then the stack. The return value goes to EAX, and its high 32 bits go to EDX.
  - `uc2_kernel_call(c, ord)`:
    - It looks up the handler, runs it inside `FpuGuard`, writes EAX/EDX, and pops the return address plus the STD/FAST stack args. CDECL pops only the return address.
    - It then sets `c.eip` to the return address (the M1 contract).
    - A KDATA ordinal, or a KFN with no handler, calls `uc2rt::fatal_unimplemented_export(ord, name)`. That writes a report naming the export and exits with code 70.
  - `FpuGuard` saves the guest FCW, FSW and MXCSR from the host registers and sets the runtime defaults (FCW `0x037F`, MXCSR `0x1F80`). Its destructor restores the guest state exactly. Every hook entry uses it.
  - Thunk table init, `void kernel::init_thunks(const Uc2Xbe *)`:
    - Each function import slot gets the sentinel `KSENTINEL_BASE + ord*4`, with `KSENTINEL_BASE = 0xFFFE0000`.
    - Each data import slot gets the guest VA of a runtime-owned object allocated in the kernel window. Its initial contents are set by `data_exports.cpp`, with one initializer per KDATA that UC2 imports.
  - `uc2_call_indirect(c, t)` and `uc2_jump_indirect(c, t)`:
    - A sentinel target becomes a kernel call; for `call`, the return address is already pushed.
    - Otherwise they binary-search `uc2_func_table`.
    - A miss appends `0x%08x` to `<data-dir>/build/hints.txt`, deduplicated, then reports `indirect miss at <target> from <caller function>` and exits with code 71.
  - `docs/notes/m2-kernel-imports.md` lists UC2's 156 imports by ordinal and name with their call-site counts from `report.json` or the shards. Each row names the task that implements it (4, 5, 6 or 7). That assignment is binding for those tasks.

- [ ] **Step 1: Write failing tests.**
  - `stdcall_pop`: a fake export with 3 STD args, called with ESP pointing at `[ret, a, b, c]`. Afterwards ESP has moved by +16, `eip == ret`, and EAX is the handler's value.
  - `fastcall_args`: ECX and EDX are seen as args 0 and 1, and only stack args are popped.
  - `cdecl_pop`: only the return address is popped.
  - `u64_return`: EDX:EAX hold the 64-bit value.
  - `unimplemented_export`: in a forked child, calling ordinal 1 with no handler exits with code 70. The report contains `AvGetSavedDataAddress`.
  - `fpu_restored`: a guest FCW of `0x027F` and an MXCSR with the DAZ bit set survive a handler that uses doubles.
  - `sentinel_call`: `uc2_call_indirect(c, 0xFFFE0000 + 3*4)` reaches the handler for ordinal 3.
  - `indirect_miss`: in a child, a miss writes `hints.txt` containing the target and exits with code 71. A data dir whose name contains `x (y), z` works.
  - `table_complete`: every ordinal 1–378 appears exactly once in `exports.inc`.
  - Gated: every one of the 156 UC2 imports has a name.
- [ ] **Step 2: Implement.**
- [ ] **Step 3: Run** `runtime/tests/run.sh`, plus the gated test with `UC2_ISO`. Expect PASS.
- [ ] **Step 4: Commit.** Message: `feat(runtime): kernel export table, dispatch and indirect calls`.

### Task 4: Guest threads, CPU token, IRQL, and time

**Files:**
- Create:
  - `runtime/src/cpu/{thread.h,thread.cpp,token.h,token.cpp,irql.cpp,time.cpp,cpuid.cpp}`
  - `runtime/tests/test_threads.cpp`
- Modify:
  - `crates/xrecomp/src/lift/int_misc.rs`: `popfd` additionally calls `uc2_set_if(ctx, addr, (v >> 9) & 1)`. Add a difftest-independent lift test that asserts the call is emitted.
  - `runtime/src/hooks.cpp`

**Interfaces:**
- Consumes: Task 3 dispatch and `UC2_KERNEL`, Task 2 memory, `Uc2XbeTls` (Task 1).
- Produces:
  - **CPU token**, an execution model ruling.
    - Exactly one guest thread executes guest code at a time.
    - `token::acquire()` / `token::release()` are futex-based and FIFO among ready threads.
    - A `timer_create` timer fires `SIGRTMIN+1` at the running thread every `quantum_us` (default 2000).
    - The handler yields the token only when the thread is in guest code, IRQL < DISPATCH_LEVEL (2), and IF = 1. Otherwise it sets `pending_yield`.
    - Every hook entry marks `in_runtime`. Hook exit honours `pending_yield`.
    - Blocking waits release the token and reacquire it on wake.
    - Write the rationale in `thread.h`: the Xbox is single-core; XAPI, D3D and game code use IRQL raises and `cli` as locks; and passing the token gives sequentially consistent memory with no `volatile` needed in lifted code. This settles the M1 obligation "memory model first".
  - `GuestThread`:
    - Holds a `GuestContext` with `eflags_rest = 0x202`, plus a guest stack from `VirtAlloc` with a guard page.
    - Holds a per-thread KPCR, KTHREAD and TLS block in guest memory, with `fs_base` pointing at the KPCR.
    - KPCR fields the game reads (observed offsets `+0x00, +0x04, +0x20, +0x24, +0x28, +0x58`):
      - `NtTib.ExceptionList = 0xFFFFFFFF`
      - `StackBase`, `StackLimit`
      - `SelfPcr`
      - `Prcb = &PrcbData`
      - `Irql` at `+0x24`
      - `PrcbData.CurrentThread` at `+0x28`
      - `+0x58`: whatever the disassembly of its readers requires. Determine it from the lifted readers (`grep 'fs_base + 0x58'` in the generated shards) and document it in `thread.h`.
    - KTHREAD's TLS pointer field (offset chosen to match what the game's TLS access code reads) points at a per-thread copy of the XBE TLS template, followed by `zero_fill` zero bytes. `*index_addr` is set to 0.
  - Kernel exports: every row of `m2-kernel-imports.md` assigned to Task 4, at minimum the ones UC2 imports among:
    - `PsCreateSystemThreadEx`, `PsTerminateSystemThread`
    - `KeDelayExecutionThread`, `NtYieldExecution`
    - `KeGetCurrentThread`, `KeSetBasePriorityThread`, `KeQueryBasePriorityThread`
    - `KeRaiseIrqlToDpcLevel`, `KfRaiseIrql`, `KfLowerIrql`
    - `KeQueryPerformanceCounter`, `KeQueryPerformanceFrequency`
    - `KeQuerySystemTime`, `KeQueryInterruptTime`
    - data export `KeTickCount`, updated each 1 ms by a runtime timer
    - `KeTimeIncrement`
  - Time constants: `KeQueryPerformanceFrequency` = 733333333. `uc2_rdtsc` = host monotonic ns × 733333333 / 1e9.
  - `uc2_cpuid`: GenuineIntel, family 6, model 8, stepping 10 (Pentium III Coppermine). Leaf 1 EDX has the P3 feature bits, including SSE and MMX. All other leaves return 0.
  - `uc2_privileged` handles `Cli` and `Sti` (IF off/on; they gate preemption), `Wbinvd` (no-op), `Jmp_ptr1632` (no redirect, per M1) and `uc2_set_if`. Anything else is fatal with the instruction name.
  - `uc2_interrupt`:
    - Vector `0x2D` with EAX service 1 (debug print) logs the string and returns. Other services are logged and return.
    - Vector 3 is fatal, with the report "int3 at …", per guest.h.
  - `uc2_store_table` (`sgdt`/`sidt`) stores a limit and base that point at runtime-owned, writable, flat descriptor tables in the kernel window, per the M1 obligation.
  - `uc2_port_in` and `uc2_port_out` use a port table in `cpu/ports.cpp`. It starts empty, and each entry carries a comment giving its evidence. An unknown port is fatal (exit code 77) and names the port, size and function.
  - `uc2_unimpl` (divide error, switch out of range) and `uc2_privileged` with an unknown instruction are also fatal, with exit code 77. `uc2_ret_mismatch` (`--check-ret`) is fatal with exit code 78.

- [ ] **Step 1: Write failing tests.** Guest code is hand-written C functions with the `void f(GuestContext*)` signature, registered in a test function table.
  - `create_join`: create 4 guest threads with `PsCreateSystemThreadEx`; each increments a guest counter 1000 times with non-atomic `M32` read-modify-write. The final counter is 4000 (single-runner property).
  - `spinner_preempted`: thread A spins on a guest flag with no kernel calls, and thread B sets the flag after a `KeDelayExecutionThread` of 10 ms. Both finish within 1 s.
  - `irql_blocks_preemption`: while A is at DISPATCH_LEVEL and spinning 50 ms, B makes no progress. After `KfLowerIrql`, B runs.
  - `cli_blocks_preemption`: the same property for `uc2_privileged(...,"Cli")`.
  - `runtime_preemption_stress`: 8 threads loop 10 000 times over a kernel export whose handler does `std::string` and `malloc` work, with the quantum set to 50 µs. The test completes with no deadlock, under a 20 s timeout.
  - `tls_copy`: each thread's TLS block equals the template plus zeros, and the blocks are distinct.
  - `qpc_rate`: the counter advances about 733 MHz over 100 ms (±5%).
  - `cpuid_p3`: the leaf 0 vendor string, and leaf 1 EAX = `0x0000068A`.
  - `sgdt_writable`: after `uc2_store_table` for `sgdt`, the 6-byte result names a base inside the kernel window, and writing a descriptor there does not fault.
  - `unknown_port`: in a child, `uc2_port_in(…, 0x1234, 4)` exits with code 77 and names the port.
  - `popfd_if`: a lift unit test in xrecomp asserting `uc2_set_if(` appears for `popfd`.
- [ ] **Step 2: Implement.**
- [ ] **Step 3: Run.**
  - `runtime/tests/run.sh`: expect PASS.
  - `cargo test -p xrecomp --release`: expect PASS.
  - Gated, with `UC2_ISO`: `real_full_lift` still passes.
- [ ] **Step 4: Commit.** Message: `feat(runtime): guest threads, CPU token, IRQL and time`.

### Task 5: Dispatcher objects, waits, DPCs, and critical sections

**Files:**
- Create:
  - `runtime/src/kernel/{objects.h,objects.cpp,wait.cpp,dpc.cpp,handles.cpp,critsec.cpp}`
  - `runtime/tests/test_sync.cpp`

**Interfaces:**
- Consumes: Task 4 threads and token, Task 3 dispatch.
- Produces:
  - Dispatcher objects live in **guest memory**, as on the Xbox: the `DISPATCHER_HEADER` Type, SignalState and WaitListHead.
  - The runtime keeps a side table `guest VA → host WaitObject`, created lazily from the header type. Signal state is always read from and written to the guest header, so guest code that inspects it directly sees the truth.
  - Types: event (notification and synchronization), semaphore, mutant (with owner and recursion), timer (with optional DPC and period).
  - Waits:
    - `KeWaitForSingleObject`, `KeWaitForMultipleObjects` (WaitAny / WaitAll, timeouts as negative-relative or absolute 100 ns units, alertable flag recorded), and the `Nt` variants via handles.
    - Return codes: `STATUS_SUCCESS + index`, `STATUS_TIMEOUT` (0x102), `STATUS_ABANDONED`.
  - Handles: `ObReferenceObjectByHandle`, `NtClose`, `NtDuplicateObject`. A handle table maps the handle values the game sees (multiples of 4, starting at 4) to objects.
  - DPCs: `KeInitializeDpc`, `KeInsertQueueDpc`, `KeRemoveQueueDpc`. One runtime DPC guest thread runs DPC routines at DISPATCH_LEVEL with the stdcall args `(Dpc, Context, Arg1, Arg2)`.
  - Critical sections: the `RtlInitializeCriticalSection`, `RtlEnterCriticalSection`, `RtlLeaveCriticalSection` and `RtlTryEnterCriticalSection` exports use the guest `RTL_CRITICAL_SECTION` layout (an embedded event), with recursion.
  - Every row of `m2-kernel-imports.md` assigned to Task 5.

- [ ] **Step 1: Write failing tests.**
  - `event_auto_reset`: a synchronization event wakes exactly one of two waiters per set.
  - `event_manual`: a notification event wakes both.
  - `semaphore_count`: release(2) wakes two waiters, and the third times out with `0x102` after a 20 ms relative timeout.
  - `mutant_recursion_owner`: recursive acquire by the owner. Release by a non-owner returns `STATUS_MUTANT_NOT_OWNED` (0xC0000046).
  - `wait_any_index`: WaitAny over `[e0, e1, e2]` with e2 set returns 2.
  - `wait_all`: WaitAll returns only after all three objects are set.
  - `timer_dpc`: `KeSetTimer` with a DPC runs the DPC routine once, within 10–50 ms, for a 10 ms timer.
  - `guest_visible_state`: after `KeSetEvent`, the guest header SignalState is 1. Guest code that writes SignalState = 0 directly makes the next wait block.
  - `blocked_waiter_releases_token`: thread A waits forever on an event, and thread B, running, sets the event after 1000 iterations of work. Both finish.
  - `critsec_recursion`
- [ ] **Step 2: Implement.**
- [ ] **Step 3: Run** `runtime/tests/run.sh`. Expect PASS.
- [ ] **Step 4: Commit.** Message: `feat(runtime): dispatcher objects, waits, DPCs, critical sections`.

### Task 6: File system and file I/O

**Files:**
- Create:
  - `runtime/src/fs/{paths.h,paths.cpp,vfs.h,vfs.cpp,disc_device.cpp,host_device.cpp}`
  - `runtime/src/kernel/file_io.cpp`
  - `runtime/tests/test_fs.cpp`

**Interfaces:**
- Consumes: `uc2fs_*` (Task 1), handles and objects (Task 5) for async completion events, and `--data-dir`.
- Produces:
  - Object namespace:
    - `\Device\CdRom0` is the disc, read-only, with the override layer `<data-dir>/override/` taking precedence per file.
    - `\Device\Harddisk0\Partition1` is `<data-dir>/saves/E`.
    - `\Device\Harddisk0\Partition2` (the Xbox's system partition; refuse writes) and `Partition3`, `Partition4` and `Partition5` are directories under `<data-dir>/saves/part<N>`.
    - `\??\D:` is linked to the CdRom device at boot. Other drive letters are created by guest calls to `IoCreateSymbolicLink`/`IoDeleteSymbolicLink`.
  - `paths::normalize(std::string_view nt_path) → std::string`. It splits on `\` and `/`, resolves `.` and `..` (never above the device root), strips trailing spaces and dots from each component, and case-folds for lookup only. On host directories, lookup scans each directory for a case-insensitive match. If two host names differ only by case, the exact-case match wins.
  - Kernel exports (every row assigned to Task 6), at minimum the ones UC2 imports among:
    - `NtCreateFile`, `NtOpenFile`, `NtReadFile`, `NtWriteFile`
    - `NtQueryInformationFile`, `NtSetInformationFile` (the information classes UC2 uses, each listed in the task report)
    - `NtQueryVolumeInformationFile`, `NtQueryDirectoryFile`, `NtQueryFullAttributesFile`
    - `NtFlushBuffersFile`, `NtFsControlFile` (only what is used)
    - `IoCreateSymbolicLink`, `IoDeleteSymbolicLink`
  - NTSTATUS and `IO_STATUS_BLOCK` follow NT semantics:
    - create dispositions;
    - `STATUS_OBJECT_NAME_NOT_FOUND` (0xC0000034), `STATUS_OBJECT_PATH_NOT_FOUND` (0xC000003A), `STATUS_END_OF_FILE` (0xC0000011), `STATUS_ACCESS_DENIED` (0xC0000022) for writes to D:, `STATUS_PENDING` never returned (I/O completes synchronously);
    - the optional Event is signalled;
    - an ApcRoutine is queued to the caller as a user APC that runs at its next alertable wait. If UC2 never passes an ApcRoutine, it is fatal with a report.
  - Every open/create logs `open <nt path> -> <host or disc path> <status>`.

- [ ] **Step 1: Write failing tests.**
  - `normalize`: these all map to the same disc file:
    - `\??\D:\SYSTEM\..\System\Default.ini`
    - `\Device\CdRom0\system\default.ini`
    - `D:/System/Default.ini.` (via a guest symlink for `D:`)
  - `override_wins`: a file in `override/System/Default.ini` is read instead of the disc copy, and a disc file without an override is still readable.
  - `disc_readonly`: `NtCreateFile` with write access on D: returns 0xC0000022.
  - `create_dispositions`: FILE_CREATE on an existing file gives 0xC0000035, and FILE_OPEN_IF, FILE_OVERWRITE_IF and FILE_OPEN behave per NT.
  - `read_eof`: reading past the end gives `0xC0000011` with Information = 0, and a partial read gives Information = the bytes read.
  - `query_directory`: wildcard `*.ini` enumeration over disc and override returns the merged set, each name once.
  - `event_completion`: the Event passed to `NtReadFile` is signalled.
  - `symlink`: `IoCreateSymbolicLink("\??\T:", "\Device\Harddisk0\Partition1\TDATA\4d570021")`. Creating and writing `T:\save.dat` lands at `<data-dir>/saves/E/TDATA/4d570021/save.dat`.
  - All tests use a data dir and disc image path containing `a b,(c)`.
- [ ] **Step 2: Implement.**
- [ ] **Step 3: Run** `runtime/tests/run.sh`. Expect PASS.
- [ ] **Step 4: Commit.** Message: `feat(runtime): NT file system over disc, override layer and save drives`.

### Task 7: Remaining kernel exports

**Files:**
- Create:
  - `runtime/src/kernel/{rtl.cpp,ex_pool.cpp,mm.cpp,hal.cpp,av.cpp,xc_crypto.cpp,misc.cpp}`
  - `runtime/tests/test_kernel_misc.cpp`

**Interfaces:**
- Consumes: Tasks 2–6.
- Produces: a handler for every remaining row of `m2-kernel-imports.md`, so that **all 156 UC2 imports have a handler or a data initializer**. Required semantics by family:
  - **Mm.**
    - `MmAllocateContiguousMemory(Ex)` and `MmFreeContiguousMemory` use `PhysAlloc` and return `KERNEL_WINDOW + pa`.
    - `MmGetPhysicalAddress` uses `va_to_pa`.
    - `NtAllocateVirtualMemory`, `NtFreeVirtualMemory` and `NtQueryVirtualMemory` use `VirtAlloc`, with MEM_RESERVE, MEM_COMMIT, MEM_RELEASE, MEM_DECOMMIT and the Xbox `MEM_NOZERO` bit honoured.
    - Also `MmQueryAllocationSize`, `MmQueryStatistics`, `MmSetAddressProtect`, `MmQueryAddressProtect`, `MmPersistContiguousMemory` (record only), and `MmMapIoSpace`/`MmUnmapIoSpace` (return the scratch range VA).
  - **Ex.** `ExAllocatePool(WithTag)`, `ExFreePool` and `ExQueryPoolBlockSize` use a pool allocator in the kernel window. `ExQueryNonVolatileSetting` and `ExSaveNonVolatileSetting` use an in-memory EEPROM image:
    - language English (1)
    - video standard NTSC-M
    - AV region NTSC
    - 480p and 720p flags off
    - game region NA
    - parental control off
    - time zone UTC

    All of these values are listed in `misc.cpp`.
  - **Rtl.** Strings (`RtlInitAnsiString`, `RtlInitUnicodeString`, `RtlAnsiStringToUnicodeString` and the others used), memory (`RtlCompareMemory`, `RtlFillMemory`, `RtlZeroMemory`, `RtlMoveMemory` and the others used), time (`RtlTimeToTimeFields`, `RtlTimeFieldsToTime`), and `RtlNtStatusToDosError`.
  - **Exceptions.** `RtlRaiseException`, `RtlUnwind` and `KeBugCheck(Ex)` are fatal, with a report. The report includes the EXCEPTION_RECORD (code, flags, address, parameters) and the guest `fs:[0]` SEH chain: each record's handler VA, each mapped to a function name.
  - **Hal.**
    - `HalReturnToFirmware` logs the reason and ends the run with exit code 0 when the reason is a reboot or quit, and 72 otherwise.
    - `HalReadSMBusValue` and `HalWriteSMBusValue` emulate the SMC (version string, AV pack = composite or HDTV, temperatures, tray state "closed with disc") and the EEPROM addresses. The values are listed in `hal.cpp`.
    - `HalGetInterruptVector`, `KeInitializeInterrupt` and `KeConnectInterrupt` record the connection, which never fires in M2. Log once per vector.
    - `HalRegisterShutdownNotification` and `HalIsResetOrShutdownPending`.
  - **Av.** `AvGetSavedDataAddress` returns 0. `AvSendTVEncoderOption` answers the options D3D queries, with values documented. `AvSetDisplayMode` logs `milestone: AvSetDisplayMode(mode=…, format=…, pitch=…, fb=…)`, and with `--stop-at display-mode` it ends the run with exit code 0.
  - **Xc.** `XcSHAInit`, `XcSHAUpdate`, `XcSHAFinal`, `XcHMAC`, `XcRC4Key`/`XcRC4Crypt` and `XcPKDecPrivate` (only if imported) are real algorithms. The key data exports (`XboxEEPROMKey`, `XboxHDKey`, `XboxSignatureKey`, `XboxLANKey`, `XboxAlternateSignatureKeys`) are fixed, non-secret placeholder bytes generated from a constant seed. Never use real console keys. A comment says saves are therefore not portable to a real Xbox.
  - **Data exports.**
    - `XboxHardwareInfo`: GPU revision A3, MCP revision B2, flags = retail, no devkit.
    - `XboxKrnlVersion`: 1.0.5838.1.
    - `LaunchDataPage`: 0, a cold boot.
    - `HalDiskCachePartitionCount`: 3.
    - `XeImageFileName`: `\Device\CdRom0\default.xbe`.
  - **Misc.**
    - `DbgPrint` formats with the guest varargs (`%s %d %x %u %c %p %S` and widths) into the log.
    - `ObfReferenceObject` and `ObfDereferenceObject`.
    - The `InterlockedIncrement`, `InterlockedDecrement`, `InterlockedExchange` and `InterlockedCompareExchange` family as FAST exports. They are atomic, though the token already serialises them.

- [ ] **Step 1: Write failing tests.**
  - `all_imports_handled`: gated, it iterates the 156 UC2 imports and asserts each has a handler or a data initializer.
  - `contig_window`: an allocated address minus `KERNEL_WINDOW` equals `MmGetPhysicalAddress`.
  - `virtual_reserve_commit`: decommitted pages read as zero after recommit unless `MEM_NOZERO`.
  - `sha1_vectors`: the FIPS 180-1 "abc" and million-'a' digests.
  - `hmac_vector`: RFC 2202 case 1.
  - `rc4_vector`: RFC 6229 key `0102030405`, offset 0.
  - `dbgprint_format`: `"%s=%d %08x"` with guest args gives `"x=-5 0000002a"`.
  - `nonvolatile_language`: returns 1.
  - `raise_exception_report`: a child exits with a non-zero code, and the report contains the exception code and the SEH chain.
  - `return_to_firmware`: the quit reason gives exit code 0.
- [ ] **Step 2: Implement.**
- [ ] **Step 3: Run.** `runtime/tests/run.sh`, plus `all_imports_handled` with `UC2_ISO` set. Expect PASS.
- [ ] **Step 4: Commit.** Message: `feat(runtime): remaining kernel exports`.

### Task 8: HLE overrides for library functions

**Files:**
- Modify:
  - `crates/xrecomp/src/profile.rs`: a `hle: Option<String>` field on `[functions."0x…"]`. The name matches `^[A-Za-z_][A-Za-z0-9_]*$` and must be unique across the profile. A function with `hle` must not also be in `exclude_functions`.
  - `crates/xrecomp/src/emit.rs`: an `hle` function's body is `uc2_hle(ctx, 0x<addr>u, "<name>");`. Discovery still walks it, so its callees stay discovered, but none of its blocks are emitted. `report.json` gains `"hle": [{"addr":…, "name":…}]`.
  - `crates/xrecomp/tests/emit.rs`
- Create:
  - `runtime/src/hle/{registry.h,registry.cpp}`
  - `runtime/tests/test_hle.cpp`
  - `docs/notes/m2-eh-design.md`

**Interfaces:**
- Consumes: profile loading (M1), the Task 3 report and fatal paths, and the `uc2_hle` hook (Task 1).
- Produces:
  - `UC2_HLE(Name) { ... }` defines `void hle_Name(GuestContext &c)` and registers it by name.
  - `uc2rt::hle_return(GuestContext &c, uint32_t eax, uint32_t stack_arg_bytes)` pops the return address plus the arguments and sets `eip`.
  - `uc2_hle(c, addr, name)` looks the name up, runs it inside `FpuGuard`, and calls the handler. If the name is not registered, it calls `fatal("HLE '<name>' at <addr> not implemented")` and exits with code 73.
  - `m2-eh-design.md` holds the design note for non-local control flow. M2 implements none of it, but M4 needs it. It covers:
    - how C++ `throw` (`_CxxThrowException` → `RtlRaiseException`) and `RtlUnwind` would map onto a host shadow stack of `jmp_buf`s keyed by guest ESP, recorded at lifted functions that register an SEH frame (the `fs:[0]` writes);
    - how EH continuation labels become extra entry points with an `f_X_at(ctx, label)` dispatcher;
    - why M2 aborts instead.

- [ ] **Step 1: Write failing tests.**
  - `hle_emit`, in xrecomp: a snippet program whose profile marks one function `hle = "Foo"` emits exactly that one-line body, and `report.json` lists it.
  - `hle_name_rules`: a bad name, a duplicate name, or an `hle` that is also excluded each gives a profile error.
  - `hle_dispatch`, in the runtime: a registered handler runs, pops its args and sets `eip`.
  - `hle_missing`: in a child, exit code 73, and the report names the function.
- [ ] **Step 2: Implement.**
- [ ] **Step 3: Run** `cargo test --workspace --release` and `runtime/tests/run.sh`. With `UC2_ISO` set, `real_full_lift` still passes, because the profile has no `hle` entries yet. Expect PASS.
- [ ] **Step 4: Commit.** Message: `feat: HLE overrides for library functions`.

### Task 9: Boot sequence, crash reports, and hang watchdog

**Files:**
- Create:
  - `runtime/src/boot.cpp`
  - `runtime/src/diag/{crash.cpp,watchdog.cpp,report.h,report.cpp,ringlog.h}`
  - `runtime/tests/test_boot.cpp`
  - `runtime/tests/fake_game/{fake_game.c,CMakeLists.txt}`: a tiny hand-written "game" `.so` with its own `uc2_func_table`.
- Modify: `runtime/src/main.cpp`.

**Interfaces:**
- Consumes: Tasks 1–8.
- Produces:
  - **Boot**, `int boot::run(const Options &)`. It runs, in order:
    1. `mem::init`
    2. open the disc
    3. `load_xbe`
    4. `kernel::init_thunks`
    5. data-export init
    6. link `\??\D:`
    7. create the main guest thread, with the stack size from `stack_commit` (minimum 64 KiB), TLS, and `eflags_rest = 0x202`
    8. call the entry function `f_<entry>`, looked up in `uc2_func_table`
  - If the entry returns, it is treated as `HalReturnToFirmware(quit)`.
  - The ring log records the last 256 kernel calls and HLE calls (ordinal or name, thread, return value) and is included in every report.
  - **Reports** go to `<data-dir>/crash/uc2-<UTC timestamp>-<pid>.txt` and are also printed to stderr. They contain:
    - the reason;
    - for each guest thread: `GuestContext` registers, the current lifted function (host PC → `dladdr` → `f_xxxxxxxx`), and the guest return-address chain (walk EBP frames while they stay inside guest stacks, max 32 frames);
    - the ring log;
    - the last 50 log lines.
  - **Crash handler.** It handles SIGSEGV, SIGBUS, SIGILL, SIGFPE and SIGABRT on an alternate signal stack. A fault at a guest address inside the 4 GiB window is reported as "guest access fault at VA x". A fault elsewhere is "runtime fault". A fault inside the handler itself (re-entry) writes a one-line fallback with `write(2)` and calls `_exit(75)`. The normal exit code is 74.
  - **Watchdog.** If a guest thread holding the token makes no kernel or HLE call for `hang_s` seconds (default 10, set by `--hang-seconds`), the watchdog samples its PC 16 times through `SIGRTMIN+2`. It reports the hottest lifted functions and exits with code 76. Waits do not count as hangs.
  - Exit codes, listed in `--help`:
    - 0: clean or milestone
    - 70: unimplemented export
    - 71: indirect miss
    - 72: abnormal firmware return
    - 73: missing HLE
    - 74: crash
    - 75: crash while reporting
    - 76: hang
    - 77: CPU trap, unknown port or privileged instruction
    - 78: return-address mismatch

    Every non-zero exit writes a report through `report.cpp`. Tasks 3, 4 and 8 use the interim reporter from Task 1, and this task switches them all to the full report.

- [ ] **Step 1: Write failing tests.** Each runs `uc2-run --game fake_game.so --iso <test image>` in a subprocess.
  - `boot_entry_runs`: the fake entry calls `DbgPrint`, then `AvSetDisplayMode`. With `--stop-at display-mode`, the exit code is 0 and the log has the milestone line.
  - `boot_tls_and_stack`: the fake entry checks its `fs:` TLS pointer and ESP range and returns 1 or 0 in a guest global. The test asserts it is 1.
  - `guest_fault_report`: the fake entry writes to VA `0x00000004`. The exit code is 74, and the report says "guest access fault" and names `f_00011000`, the fake entry.
  - `runtime_fault_report`: a test-only HLE handler dereferences NULL. The exit code is 74, and the report says "runtime fault".
  - `fault_while_reporting`: with `UC2RT_TEST_FAULT_IN_REPORT=1`, the exit code is 75 within 5 s.
  - `hang_report`: the fake entry spins forever with `--hang-seconds 2`. The exit code is 76, and the report names the spinning function.
  - `paths_with_punctuation`: all of the above pass with the data dir and image under `t (1), x`.
- [ ] **Step 2: Implement.**
- [ ] **Step 3: Run** `runtime/tests/run.sh`. Expect PASS.
- [ ] **Step 4: Commit.** Message: `feat(runtime): boot sequence, crash reports and hang watchdog`.

### Task 10: Boot UC2 to the display-mode call (M2 exit)

**Files:**
- Create:
  - `runtime/tests/real_boot.sh`, gated on `UC2_ISO`
  - `docs/notes/m2-results.md`
- Modify: whatever the boot reveals, in the owning task's files, each change with its own unit test. HLE overrides go in `profiles/1f6e3417b6a912b5d3503593fd54d9b7a92c4bd0.toml` plus `runtime/src/hle/*.cpp`.

**Interfaces:**
- Consumes: everything above.
- Produces:
  - `real_boot.sh` runs `scripts/build-game.sh` and then `uc2-run --iso "$UC2_ISO" --game … --stop-at display-mode --hang-seconds 20` with a 120 s timeout. It passes on exit code 0 with the milestone line present.
  - `m2-results.md` contains:
    - every blocker found, in order, with its fix and the test that pins it;
    - every HLE override, with the function's identity evidence (strings, call pattern, library section);
    - every guest file opened, by path only;
    - the guest threads created;
    - the kernel exports actually called, with counts;
    - wall time to the milestone.

- [ ] **Step 1: Run the boot loop.** Run `real_boot.sh`. On each failure, read the report and fix the root cause in the owning component, with a unit test, using the rules below. Then rerun.
  - **Unimplemented export (70):** implement it in its family file with a test, and add its row to `m2-kernel-imports.md`.
  - **Indirect miss (71):**
    - Add the target to the profile's `extra_entries` with a comment giving the evidence.
    - Then make the gated `real_full_lift` and `compile-check` pass again, and rerun.
    - The hints file is the evidence. Never point `extra_entries` at a target without checking it decodes as code.
  - **Hang (76) or guest fault (74) inside a hardware-facing library section (DSOUND, XPP, XNET, XONLINE):**
    - Identify the library entry point the game called. Use evidence: section, callers, strings, argument shapes.
    - Override it with an `hle` entry that implements the documented "no device present" behaviour. Allowed answers:
      - `DirectSoundCreate` succeeds with a device object whose methods are themselves HLE no-ops that keep state consistent;
      - `XInitDevices` is a no-op;
      - `XGetDevices` reports 0 devices;
      - `XNetStartup` returns "no network".
    - Write each in `m2-results.md` with the evidence.
  - **Hang or fault in D3D before `AvSetDisplayMode`:**
    - Stop.
    - Record exactly what D3D touched in `m2-results.md`.
    - Report BLOCKED. That is the M3 GPU decision, and must not be resolved with hacks here.
  - **Guest fault anywhere else:** treat it as a recompiler or runtime bug.
    - Reproduce it with the smallest test you can (a difftest snippet or a runtime unit test), then fix it.
    - Never patch around a fault in the profile.
- [ ] **Step 2: Run the full verification.**
  - `real_boot.sh`
  - `cargo test --workspace --release`
  - `runtime/tests/run.sh`
  - gated `real_full_lift`
  - launcher ctest
  - `packaging/test-check-no-game-data.sh`

  All must pass.
- [ ] **Step 3: Commit.** Message: `test: UC2 boots to AvSetDisplayMode (M2 exit)`, plus a separate commit for each fix made during the loop.

### Task 11: Real-function difftest from the user's disc

**Files:**
- Create: `crates/difftest/tests/real_functions.rs`, gated on `UC2_ISO`.
- Modify: `crates/difftest/src/case.rs` only if extra guest pages are needed for stack-only functions.

**Interfaces:**
- Consumes:
  - `xrecomp` discovery over the real program
  - `lift_function` with the program's real partition
  - the difftest native and lifted runners (M1)
- Produces: a gated test that does the following.
  - Select up to 300 real functions, with a fixed seed `0x5EED`. A function qualifies when:
    - it has no `call`;
    - it has no indirect jump;
    - every memory operand is `[esp±d]` or `[ebp±d]`, after a standard prologue;
    - it ends in `ret`/`ret n`;
    - its body is at most 200 instructions.
  - Run each function on 8 random register states with a 4 KiB random stack page, through the native and lifted runners. Compare bit-exactly.
  - The test fails on any mismatch, reporting the function address. It also fails if fewer than 100 functions qualify, and prints the count.
  - The bytes are read from the disc at test time. Nothing is written into the repo.

- [ ] **Step 1: Write the test.**
- [ ] **Step 2: Run it.** `UC2_ISO=… cargo test -p difftest --release --test real_functions -- --nocapture`. Expect PASS with ≥ 100 functions checked. If a mismatch appears, it is a lifter bug: fix it with a snippet difftest first.
- [ ] **Step 3: Commit.** Message: `test(difftest): bit-exact check of real leaf functions from the disc`.

---

## M3 decision (not part of this plan)

M3 must choose how the `D3D` section is replaced before the first frame. There are two options:

- **(a) HLE at the D3D8 API (the spec's choice).** Identify the D3D entry points in the section, and override them with `hle` entries backed by Vulkan. The work is identifying and implementing the API surface the game uses. It also needs push-buffer handling for D3D's inline writes in game code.
- **(b) Run the recompiled D3D unchanged.** Interpret the NV2A push buffer and registers it programs, rendering with Vulkan at a scaled resolution.

Task 10's `m2-results.md` records exactly what D3D touched before `AvSetDisplayMode`. That evidence, plus a short spike, decides it with the user before the M3 plan is written.
