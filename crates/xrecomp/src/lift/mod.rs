//! Lifts discovered guest functions to C.
//!
//! Each function becomes `void NAME(GuestContext *ctx)` (NAME is
//! `f_%08x` of its start unless given). The entry block is emitted first,
//! the others in address order; each block is a label `L_%08x:;` (emitted
//! only when some `goto` targets it; the `;` lets a declaration follow).
//! Every block ends in a `goto`, a `return`, or falls into the next emitted
//! block, so control never runs off the end of the function. Flag outputs
//! are assigned only for flags live after the instruction. Unsupported
//! instructions become `uc2_unimpl(ctx, addr, "<Mnemonic>");` and are
//! counted in [`LiftCtx::unimpl`]; the lifter never panics on guest code.
//!
//! Supported: `nop`, the integer instructions (see [`int`]), `lock`
//! atomics and `xchg` with memory (see `atomic`), string instructions
//! (see `string`), system and privileged instructions as runtime calls
//! (see `system`; a standalone `int3` is `uc2_interrupt(ctx, addr, 0x3u);`
//! like `int 3` and ends the path, R47; in an `int 2Dh; int3` pair the CC is
//! not an instruction of its own and emits nothing, R56),
//! the x87 FPU (see `x87`), SSE1 (see `sse`), MMX with the SSE1 integer
//! extensions (see `mmx`; MMX registers alias the x87 registers), and
//! control flow (calls and every terminator, see [`control`]).
//!
//! Callees are named `f_%08x`; [`prototypes`] lists the declarations a
//! function's C needs besides `guest.h` (Task 16 puts the union of them at
//! the top of each shard).

mod atomic;
pub mod cond;
mod control;
mod flags;
mod int;
mod int_alu;
mod int_misc;
mod int_muldiv;
mod int_shift;
mod mmx;
mod operand;
mod sse;
mod string;
mod system;
mod x87;

use crate::discover::{Block, Function, Program, Terminator, discover_snippet};
use crate::liveness::{self, Flags};
use crate::profile::Profile;
use iced_x86::{FlowControl, Instruction, Mnemonic};
use std::cell::RefCell;
use std::collections::{BTreeMap, BTreeSet};
use std::fmt::Write as _;
use std::ops::Range;

pub use control::{kernel_slots_from_xbe, prototypes};

/// Lifting configuration and statistics shared across functions.
#[derive(Debug, Default)]
pub struct LiftCtx<'a> {
    /// The kernel import thunk table (calls through it become kernel calls).
    pub kernel_thunk: Range<u32>,
    /// Kernel import slots: slot address → kernel ordinal (see
    /// [`kernel_slots_from_xbe`]).
    pub kernel_slots: BTreeMap<u32, u32>,
    pub profile: Option<&'a Profile>,
    /// Check popped return addresses against the expected ones.
    pub check_ret: bool,
    /// Flags live on entry to each function of the program
    /// ([`liveness::entry_live_ins`]), for `TailCall`s. `None`, or a target
    /// missing from the map, leaves every flag live at a tail call.
    /// [`crate::emit::emit`] computes it when `None`.
    pub entry_live: Option<&'a BTreeMap<u32, Flags>>,
    /// Unsupported instructions emitted as `uc2_unimpl`, by mnemonic, plus
    /// "call to unknown function" (direct calls and tail calls to targets
    /// that are not functions of the program), "kernel slot" and "halt".
    pub unimpl: RefCell<BTreeMap<String, u64>>,
    /// Exception handling ([`crate::eh`]): the functions that get a landing,
    /// and the continuations written to `functions.c`.
    pub eh: crate::eh::EhInfo,
}

#[derive(Debug, Clone, PartialEq, Eq, thiserror::Error)]
pub enum LiftError {
    #[error("function {0:#010x} has no block at its start")]
    NoEntryBlock(u32),
    #[error("block {from:#010x} branches to {to:#010x}, which is not a block of the function")]
    MissingBlock { from: u32, to: u32 },
}

/// Whether the profile marks the function at `start` `flags_live_out`.
pub fn flags_live_out(profile: Option<&Profile>, start: u32) -> bool {
    profile
        .and_then(|pr| pr.functions.get(&start))
        .is_some_and(|fi| fi.flags_live_out)
}

/// C text of `void f_%08x(GuestContext *ctx)` for `f`. Status flags are live
/// at function exits iff the profile marks the function `flags_live_out`;
/// at a tail call, what is live is the target's entry live-in
/// ([`LiftCtx::entry_live`]).
pub fn lift_function(p: &Program, f: &Function, cx: &LiftCtx) -> Result<String, LiftError> {
    let info = cx.profile.and_then(|pr| pr.functions.get(&f.start));
    let name = format!("f_{:08x}", f.start);
    if let Some(h) = info.and_then(|i| i.hle.as_deref()) {
        // Replaced by the runtime; the original body is not emitted (its
        // callees stay discovered, so other callers still have them).
        return Ok(format!(
            "void {name}(GuestContext *ctx) {{\n  uc2_hle(ctx, 0x{:08x}u, \"{h}\");\n}}\n",
            f.start
        ));
    }
    let live_out = flags_live_out(cx.profile, f.start);
    let body = emit_function(f, &name, live_out, Some(p), cx)?;
    // Entry calls into the runtime (a hook, then the trace log), then the
    // function as usual.
    let head = format!("void {name}(GuestContext *ctx) {{\n");
    let mut body = body;
    if let Some(h) = info.and_then(|i| i.hook.as_deref()) {
        let prologue = format!("  uc2_hle(ctx, 0x{:08x}u, \"{h}\");\n", f.start);
        body = body.replacen(&head, &format!("{head}{prologue}"), 1);
    }
    if let Some(h) = info.and_then(|i| i.hook_exit.as_deref()) {
        // The body becomes `<name>_inner`; the wrapper runs it, then the
        // exit hook (after the guest `ret`).
        let inner = body.replacen(&head, &format!("static void {name}_inner(GuestContext *ctx) {{\n"), 1);
        body = format!(
            "{inner}{head}  {name}_inner(ctx);\n  uc2_hle(ctx, 0x{a:08x}u, \"{h}\");\n}}\n",
            a = f.start
        );
    }
    if info.is_some_and(|i| i.trace) {
        // Traced: the body becomes `<name>_body`, wrapped by entry and
        // return logs (`@trace`, `@traceret`).
        let inner = body.replacen(&head, &format!("static void {name}_body(GuestContext *ctx) {{\n"), 1);
        body = format!(
            "{inner}{head}  uc2_hle(ctx, 0x{a:08x}u, \"@trace\");\n  {name}_body(ctx);\n  uc2_hle(ctx, 0x{a:08x}u, \"@traceret\");\n}}\n",
            a = f.start
        );
    }
    Ok(body)
}

/// [`lift_snippet_named`] with the name `f_%08x` of `va` and a fresh context.
pub fn lift_snippet(code: &[u8], va: u32) -> Result<String, LiftError> {
    lift_snippet_named(code, va, &format!("f_{va:08x}"), &LiftCtx::default())
}

/// Lifts a self-contained snippet (see [`discover_snippet`]) as
/// `void NAME(GuestContext *ctx)`. Reaching `va + code.len()` returns; all
/// flags are live there. Direct calls go through `uc2_call_indirect` (a
/// snippet has no program). The name lets several snippets at the same `va`
/// (difftest cases) share one C file.
pub fn lift_snippet_named(
    code: &[u8],
    va: u32,
    name: &str,
    cx: &LiftCtx,
) -> Result<String, LiftError> {
    emit_function(&discover_snippet(code, va), name, true, None, cx)
}

fn emit_function(
    f: &Function,
    name: &str,
    live_out: bool,
    p: Option<&Program>,
    cx: &LiftCtx,
) -> Result<String, LiftError> {
    let entry = f
        .blocks
        .get(&f.start)
        .ok_or(LiftError::NoEntryBlock(f.start))?;
    let entry_live = |t: u32| cx.entry_live.and_then(|m| m.get(&t).copied());
    let live = liveness::analyze_with(f, live_out, &entry_live);
    let order: Vec<&Block> = std::iter::once(entry)
        .chain(f.blocks.values().filter(|b| b.start != f.start))
        .collect();

    let mut targets = BTreeSet::new();
    let mut bodies = Vec::with_capacity(order.len());
    for (k, b) in order.iter().enumerate() {
        let mut s = String::new();
        for i in &b.insts {
            if is_branch(i) {
                // Lowered by the terminator below.
                let _ = writeln!(s, "  /* {:08x}: {i} */", i.ip32());
            } else {
                lift_inst(&mut s, i, live.live_after(i.ip32()), p, cx);
            }
        }
        let next = order.get(k + 1).map(|n| n.start);
        control::terminator(&mut s, f, b, p, next, &mut targets, cx)?;
        bodies.push(s);
    }

    let heads = loop_heads(f);
    let mut out = format!("void {name}(GuestContext *ctx) {{\n  (void)ctx;\n");
    if cx.eh.landings.contains(&f.start) {
        out.push_str(LANDING);
    }
    for (b, body) in order.iter().zip(&bodies) {
        if targets.contains(&b.start) {
            let _ = writeln!(out, "L_{:08x}:;", b.start);
        }
        if b.start == f.start || heads.contains(&b.start) {
            out.push_str(SAFEPOINT);
        }
        out.push_str(body);
    }
    out.push_str("}\n");
    Ok(out)
}

/// The landing of a function that installs an exception frame (ABI 5): a
/// C++ exception continuation in this frame resumes here.
pub const LANDING: &str = "  UC2Landing uc2_land;\n  uc2_land_push(ctx, &uc2_land);\n  \
     if (setjmp(uc2_land.jb)) {\n    uc2_land_resume(ctx, &uc2_land);\n    return;\n  }\n";

/// The preemption poll (R11b), emitted before the first instruction of the
/// function entry and of every loop header (after its label, if any). The
/// runtime's timer sets `ctx->preempt`; `uc2_safepoint` may switch guest
/// threads, so switches happen only between guest instructions, and every
/// loop, even one without calls, reaches a poll each iteration.
pub const SAFEPOINT: &str = "  if (__builtin_expect(ctx->preempt, 0)) uc2_safepoint(ctx);\n";

/// Loop headers of `f`: blocks that a branch at or after their own address
/// jumps to (a backward edge or a self-loop). Branch source is the block's
/// last instruction; fall-through edges are forward by construction.
pub fn loop_heads(f: &Function) -> BTreeSet<u32> {
    let mut heads = BTreeSet::new();
    for b in f.blocks.values() {
        let src = b.insts.last().map_or(b.start, |i| i.ip32());
        let succ: Vec<u32> = match &b.term {
            Terminator::Fallthrough(t) | Terminator::Jump(t) => vec![*t],
            Terminator::Branch { taken, not_taken } => vec![*taken, *not_taken],
            Terminator::Switch { targets, .. } => targets.clone(),
            _ => Vec::new(),
        };
        for t in succ {
            if t <= src && f.blocks.contains_key(&t) {
                heads.insert(t);
            }
        }
    }
    heads
}

/// Control transfers lowered by the block terminator, not as instructions.
fn is_branch(i: &Instruction) -> bool {
    matches!(
        i.flow_control(),
        FlowControl::UnconditionalBranch
            | FlowControl::ConditionalBranch
            | FlowControl::IndirectBranch
            | FlowControl::Return
    )
}

/// Instructions that end a path (discovery's `Halt`).
fn halts(i: &Instruction) -> bool {
    i.mnemonic() == Mnemonic::Hlt
        || matches!(
            i.flow_control(),
            FlowControl::Exception | FlowControl::Interrupt
        )
}

fn unimpl(out: &mut String, addr: u32, what: &str, cx: &LiftCtx) {
    let _ = writeln!(out, "  uc2_unimpl(ctx, 0x{addr:08x}u, \"{what}\");");
    *cx.unimpl.borrow_mut().entry(what.to_string()).or_default() += 1;
}

fn unimpl_inst(out: &mut String, i: &Instruction, cx: &LiftCtx) {
    unimpl(out, i.ip() as u32, &format!("{:?}", i.mnemonic()), cx);
}

/// Appends the C for one non-branch instruction.
fn lift_inst(out: &mut String, i: &Instruction, live: Flags, p: Option<&Program>, cx: &LiftCtx) {
    let _ = writeln!(out, "  /* {:08x}: {i} */", i.ip32());
    if i.mnemonic() == Mnemonic::Call {
        if !control::call(out, i, p, cx) {
            unimpl_inst(out, i, cx);
        }
        return;
    }
    let body = match i.mnemonic() {
        Mnemonic::Nop => Some(String::new()),
        // A standalone CC: the same call as `int 3` (CD 03). Ends the path
        // (discovery's `Halt`); the terminator returns. (The CC of an
        // `int 2Dh; int3` pair is never decoded, R56.)
        Mnemonic::Int3 => Some(format!(
            "  uc2_interrupt(ctx, 0x{:08x}u, 0x3u);\n",
            i.ip32()
        )),
        _ if string::is_string(i) => string::lift(i, live),
        _ if system::is_system(i) => system::lift(i),
        _ if x87::is_x87(i) => x87::lift(i, live),
        _ if sse::is_sse(i) => sse::lift(i, live),
        _ if mmx::is_mmx(i) => mmx::lift(i),
        _ => int::lift(i, live),
    };
    match body {
        Some(b) => out.push_str(&b),
        None => unimpl_inst(out, i, cx),
    }
}
