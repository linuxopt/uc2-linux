# Exceptions: C++ `throw`/`catch` and SEH `__try` in recompiled code

The engine relies on exceptions in normal play: `StaticLoadObject` wraps
`GetPackageLinker` in `try`/`catch`, and loading the character roster throws
"Can't resolve package name" for the placeholder entry `--`, which the engine
catches and treats as "no object". Until exceptions worked, the run ended
there, in the CTF-Aqueduct level load.

## What the game uses

- **MSVC x86 C++ EH.** A function with exception frames pushes a handler
  thunk `mov eax, FuncInfo; jmp __CxxFrameHandler`. Its FuncInfo (magic
  `0x19930520..22`) names the unwind actions (destructor funclets) and the
  catch blocks. A catch block returns the address its function continues at
  (`mov eax, cont; ret`), and `_JumpToContinuation` jumps there with the
  frame's EBP/ESP restored. UC2 has 104 such frames, 12 catch blocks and 314
  unwind actions.
- **SEH `__try` (VC7 `__SEH_prolog`).** The function does
  `push scopetable; call __SEH_prolog`, and the helper builds the frame for its
  caller, with `_except_handler3`. Scope table entries are
  `{prev level, filter, handler}`. Filters and `__finally` blocks are called;
  `__except` blocks are jumped to, like continuations. The CRT's
  `CallCatchBlock` is one of these.

## Recompiler (`crates/xrecomp/src/eh.rs`)

Discovery runs again until nothing new turns up. Each round adds as function
entries:
- the catch blocks;
- the unwind actions;
- the SEH filters and `__finally` blocks;
- `_except_handler3`;
- the continuations, which are the catch blocks' `mov eax, imm; ret` targets
  plus the `__except` blocks.

A continuation is lifted as a function of its own. It ends with the frame's
`ret`. It may be code that discovery never reached, such as past the
function's last `ret`, or the middle of a block.

The functions that install a frame (`mov fs:[0], esp`) or call an SEH prolog
helper open with a **landing** (ABI 5):

```c
UC2Landing uc2_land;
uc2_land_push(ctx, &uc2_land);
if (setjmp(uc2_land.jb)) { uc2_land_resume(ctx, &uc2_land); return; }
```

`functions.c` gets `uc2_eh_continuations[]` (sorted) with
`uc2_eh_continuation_count`.

## Runtime

- **`RtlRaiseException`** (`kernel/rtl.cpp`) walks the chain at `fs:[0]`. It
  calls each handler with a CONTEXT and a dispatcher word in a scratch frame
  below ESP.
  - Like NT, it puts a dispatcher registration node on top of the chain while
    each handler runs. MSVC's `_UnwindNestedFrames` saves the chain head
    around `RtlUnwind` and links it back afterwards. Without that node it
    relinks a dead frame, and a throw from inside a catch block walks garbage.
  - The node's handler is a marker that the loops skip.
- **`RtlUnwind`** calls every handler above the target frame with
  `EXCEPTION_UNWINDING`, unlinks each one, then returns. Every caller passes
  the return address as TargetIp, so returning is the same as continuing
  there.
- **The jump to a continuation** (`cpu/eh.cpp`): `uc2_jump_indirect` to an
  address in the continuation table `longjmp`s to the landing of the frame
  with `entry_esp == EBP + 4`. That frame runs the continuation and returns,
  as the guest function would have.
  - The abandoned host frames' runtime state is put right at the landing: the
    FPU guard chain is reset to the landing's, and `in_runtime` is 0 because
    the jump comes from guest code.
  - Landings are per thread. A push drops entries at or below the new frame,
    since those functions have returned. A resume drops entries below its
    target.
- `call_guest(..., either_conv)` accepts handlers that leave their arguments
  on the stack (cdecl).

## Diagnostics

- `UC2_EH_LOG=1`: every handler call and its result, and every unwind.
- Trace builds (`UC2_TRACE_FUNCS`):
  - `UC2_TRACE_LIMIT=n` raises the per-function cap (default 40).
  - `UC2_TRACE_HEX=1` shows the first 16 bytes behind pointer arguments that
    aren't text.
  - Arguments that point at text are always shown as strings.

## Also fixed on the way

`MmSetAddressProtect` on kernel-window pages changes the host mapping.
Freeing those pages (`forget_prot`) now maps them read-write again. Before
this, the next contiguous allocation that reused them faulted while the
runtime zeroed it. This happened in the match's first frames.

The display no longer blocks the emulated GPU. The flip ran on the interrupt
(DPC) thread and waited forever for a swapchain image when the window wasn't
being shown (X11 FIFO), so vblanks stopped. Now the image is acquired without
waiting, the frame is dropped when no image is free, and mailbox
presentation is preferred.
