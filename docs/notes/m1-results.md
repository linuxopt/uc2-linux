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
which git ignores.

## Numbers

Measured on a 24-thread AMD Ryzen 9 7900X3D with clang 23.1.4 and
rustc 1.99.1 (release build).

| | |
|---|---|
| Functions | 13,031 |
| Basic blocks | 164,089 |
| Instructions | 1,020,685 |
| Jump tables (switches) | 268 |
| Speculative seeds rejected | 2,008 |
| Bad decodes | 0 |
| Generated C | 115.8 MB: 27 shards of 500 functions, plus `functions.c` |
| Lift time (`xrecomp lift`: discover, lift, write) | 0.66 s wall |
| Compile and link time (`compile-check.sh`, 28 objects in parallel, `-O1`) | 24 s wall |
| `uc2_game_check.so` | 26,121,176 bytes (24.9 MiB) |
| Unimplemented instructions | 70 (5 kinds) before Task 17, 0 after |

The generated code still calls `uc2_unimpl` in two places, but only as runtime
traps for things that would also fault on the real CPU, so they are not
unimplemented instructions. There are 554 divide-error checks for `div`/`idiv`
and 268 `default:` arms for switch indices out of range.

## What Task 17 closed

Before this task there were 70 unimplemented sites of 5 kinds. All are gone:

- **int3** (64 sites): lowered to `uc2_interrupt(ctx, addr, 3)`, the same call
  `int 3` uses. It still ends the path.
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
