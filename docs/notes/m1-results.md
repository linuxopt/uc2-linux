# M1 results: full-game recompile check

M1 is done when the whole game XBE (sha1 `1f6e3417…`) lifts with no
unimplemented instruction and the generated C compiles warning-free and links.
The gated test `crates/xrecomp/tests/real_full_lift.rs` checks this; it runs
when `UC2_ISO` points at the disc image:

```sh
UC2_ISO=/path/to/disc.iso cargo test -p xrecomp --release --test real_full_lift -- --nocapture
```

It runs `xrecomp lift "$UC2_ISO" -o target/uc2-gen --check-ret`, then
`scripts/compile-check.sh target/uc2-gen`. The output stays under `target/`,
which git ignores. The test also fails unless every hit of the whole-program
checks in `report.json` is allowlisted in the profile (see below).

## Numbers

Measured on a 24-thread AMD Ryzen 9 7900X3D with clang 23.1.4 and
rustc 1.99.1 (release build), after the final fix wave (R55–R60). The
Task 17 numbers are in brackets.

| | |
|---|---|
| Functions | 13,017 [13,031] |
| Basic blocks | 163,419 [164,089] |
| Instructions | 1,016,320 [1,020,685] |
| Jump tables (switches) | 268 |
| Speculative seeds rejected | 2,022 [2,008] |
| Bad decodes | 0 |
| Generated C | 115.3 MB: 27 shards of 500 functions, plus `functions.c` [115.8 MB] |
| Lift time (`xrecomp lift`: discover, lift, checks, write) | 1.19 s wall [0.66 s] |
| Compile and link time (`compile-check.sh`, 28 objects in parallel, `-O1`) | 25 s wall [24 s] |
| `uc2_game_check.so` | 25,985,464 bytes (24.8 MiB) [26,121,176] |
| Unimplemented instructions | 70 (5 kinds) before Task 17, 0 after |
| Check hits (all allowlisted) | 3, all `entry_flag_livein` |

The final fix wave removed 14 speculative functions: 4 data constants that
split real code at a fall-through (0x41950, 0x41e94, 0x461a0, 0x80394) and
10 that pointed strictly inside accepted speculative code (0x14385,
0x16c16, 0x200b3, 0x24a94, 0x31f38, 0x7588e, 0x100014, 0x200000, 0x223500,
0x23002b). The lift is slower because discovery reruns a pass when a seed
is vetoed and because of the program-wide entry live-in fixed point and the
checks.

The generated code still calls `uc2_unimpl` in two places, but only as runtime
traps for things that would also fault on the real CPU, so they are not
unimplemented instructions. There are 554 divide-error checks for `div`/`idiv`
and 268 `default:` arms for switch indices out of range.

## What Task 17 closed

Before this task there were 70 unimplemented sites of 5 kinds. All are gone:

- **int3** (64 sites): lowered to `uc2_interrupt(ctx, addr, 3)`, the same call
  `int 3` uses. It still ends the path. The final fix wave (R56) made
  `int 2Dh; int3` one unit that continues past the CC, so 63 standalone
  sites remain (the 64th, at 0x269dc5 in the DbgPrint-style 0x269d98, now
  resumes into the `leave; ret 4` it used to drop).
- **xlatb** (3 sites): `AL = M8(segment base + EBX + AL)`. An `fs:` override
  is honoured. Difftested.
- **jmp far sel:off** (1 site): a CS reload that jumps to the next
  instruction. Discovery now treats a direct far jump as a jump to its offset,
  because the guest's segments are flat. Before this, the code after the jump
  was not discovered at all. The lifter calls `uc2_privileged` with the name
  `Jmp_ptr1632` before the jump. `jmp far m16:32` calls `uc2_privileged` and
  then `uc2_jump_indirect` to the offset.
- **enter with nesting level > 0** and **mov r/m, sreg** (1 site each): both
  sit in misaligned speculative functions. Each seed is a data constant (an
  integer table, a stored immediate) that points strictly inside an
  instruction of other code. The new profile list `exclude_functions` rejects
  these two seeds. They had duplicated about 1,700 instructions and 218 blocks
  of real code.

  Both forms are implemented anyway:
  - `enter` with any nesting level follows the SDM algorithm and is
    difftested for levels 1, 2, 3, 5, 31 and 33.
  - Segment-register moves call `uc2_privileged` with their iced `Code` name
    and leave the destination unchanged.

`emit` now refuses programs that would need more than 9,999 shard files
(`EmitError::TooManyShards`, exit code 1), so every shard name stays
`shard_` + 4 digits.

## Whole-program checks (R57)

`report.json` lists, under `checks`, the hits of four static checks, each
with `hits` and `unallowed` (the hits the profile does not allowlist), plus
`stale_allows`:

- `entry_flag_livein`: functions with a status flag live on entry.
- `calls_flags_live_after`: calls after which a status flag is live, to a
  callee that is not `flags_live_out`.
- `fallthrough_splits`: fall-throughs into another function's entry that
  nothing else references directly.
- `int3_terminated_after_int2d`: an int3 that ends its path right after an
  `int 2Dh`.

Known benign hits are listed in the profile, one table per hit:

```toml
[[allow]]
check = "entry_flag_livein"   # a check name from report.json
addr = 0x0031627a             # the address the check reports
reason = "why this hit is not a bug"
```

Unknown check names and empty reasons are profile errors. `xrecomp lift`
prints each unallowed hit and each allow entry that no longer hits, and
`real_full_lift` fails on either. The real XBE has three hits, all
allowlisted: 0x2b35c5 and 0x2b3e55 (CRT libm entries that read the ZF the
`flags_live_out` helpers 0x2b7d20/0x2b7cdd return just before) and 0x31627a
(saves and restores EFLAGS with `pushfd`/`popfd` around a callback).

## Documented limitations and divergences

- **Reference CPU.** For results the manuals leave undefined or approximate,
  the reference is the host CPU (AMD Ryzen 9 7900X3D), not the Xbox's Pentium
  III. This affects:
  - 16-bit `shld`/`shrd` with counts above 16
  - how `rcl`/`rcr` set OF when the count wraps
  - `fcomi` C1
  - TOP after `emms`
  - the `rcpps`/`rsqrtps` approximations
  - DAZ in MXCSR
- **FP exceptions.** Unmasked x87 and SSE exceptions are not modelled.
- **Misaligned atomics.** They rely on the x86 host's split-lock behaviour.
- **C++ EH funclets.** Exception-handling funclets are not discovered yet.
- **Unbounded switches.** 27 jump tables have no bound check. They are read up
  to the first entry that does not point at code.
- **Runtime obligations for M2:**
  - Initialize `eflags_rest` to 0x202.
  - Kernel-call contract: pop the return address and the stdcall arguments,
    and put the return address in `ctx->eip`.
  - Sync the host FSW, FCW and MXCSR at runtime boundaries. The guest MXCSR is
    read with `_mm_getcsr`.
  - `uc2_privileged` decodes the operands at the given address, for far jumps
    and segment-register moves as for the other privileged instructions.
  - **Thunk slots.** About 130 sites load kernel thunk slots as data
    (`mov esi,[39D5xxh]; call esi`). The runtime must put sentinel addresses
    in the function slots, and `uc2_call_indirect` / `uc2_jump_indirect`
    must map them back to their ordinals and the kernel-call contract.
    Data-export slots hold guest addresses.
  - **`popfd` never loads IF** (2 sites).
  - **Non-local control flow** needs a design: SEH and `RtlUnwind`, C++
    throw (`appErrorf`), and guest `longjmp` (for example a shadow stack of
    host `jmp_buf`s keyed by guest ESP).
  - **Memory model first.** Decide the guest memory model before any
    performance work (`restrict`, caching `uc2_mem`, `-fvisibility=hidden`).
    Spin-wait loops are currently safe only because `may_alias` accesses are
    reloaded.
  - `--check-ret` is on by default in M2 development builds.
  - The difftest of real functions from the user's disc is deferred to M2
    (R57).
  - `fnsave`/`frstor` use host pointer arithmetic, so their 108-byte area
    does not wrap at 4 GiB.
  - `uc2_interrupt`: vector 3 from a standalone int3 never returns; vector
    0x2D resumes at addr + 2, or addr + 3 after `int 2Dh; int3` (guest.h).
