//! Lifts discovered guest functions to C.
//!
//! Each function becomes `void NAME(GuestContext *ctx)` (NAME is
//! `f_%08x` of its start unless given). The entry block is emitted first,
//! the others in address order; each block is a label `L_%08x:` (emitted
//! only when some `goto` targets it). Flag outputs are assigned only for
//! flags live after the instruction. Unsupported instructions become
//! `uc2_unimpl(ctx, addr, "<Mnemonic>");` and are counted in
//! [`LiftCtx::unimpl`]; the lifter never panics on guest code.
//!
//! Supported so far: `mov` (GPR/memory/immediate forms), `add`, `nop`, and
//! the `Fallthrough`/`Jump`/`Exit` terminators. Other terminators lower to
//! `uc2_unimpl` + `return;`.

mod flags;
mod operand;

use crate::discover::{Block, Function, Program, Terminator, discover_snippet};
use crate::liveness::{self, Flags};
use crate::profile::Profile;
use iced_x86::{FlowControl, Instruction, Mnemonic};
use std::cell::RefCell;
use std::collections::{BTreeMap, BTreeSet};
use std::fmt::Write as _;
use std::ops::Range;

/// Lifting configuration and statistics shared across functions.
#[derive(Debug, Default)]
pub struct LiftCtx<'a> {
    /// The kernel import thunk table (calls through it become kernel calls).
    pub kernel_thunk: Range<u32>,
    pub profile: Option<&'a Profile>,
    /// Check popped return addresses against the expected ones.
    pub check_ret: bool,
    /// Unsupported instructions emitted as `uc2_unimpl`, by mnemonic.
    pub unimpl: RefCell<BTreeMap<String, u64>>,
}

#[derive(Debug, Clone, PartialEq, Eq, thiserror::Error)]
pub enum LiftError {
    #[error("function {0:#010x} has no block at its start")]
    NoEntryBlock(u32),
    #[error("block {from:#010x} branches to {to:#010x}, which is not a block of the function")]
    MissingBlock { from: u32, to: u32 },
}

/// C text of `void f_%08x(GuestContext *ctx)` for `f`. Status flags are live
/// at function exits iff the profile marks the function `flags_live_out`.
pub fn lift_function(p: &Program, f: &Function, cx: &LiftCtx) -> Result<String, LiftError> {
    let _ = p; // Call targets (later tasks).
    let live_out = cx
        .profile
        .and_then(|pr| pr.functions.get(&f.start))
        .is_some_and(|fi| fi.flags_live_out);
    emit_function(f, &format!("f_{:08x}", f.start), live_out, cx)
}

/// [`lift_snippet_named`] with the name `f_%08x` of `va` and a fresh context.
pub fn lift_snippet(code: &[u8], va: u32) -> Result<String, LiftError> {
    lift_snippet_named(code, va, &format!("f_{va:08x}"), &LiftCtx::default())
}

/// Lifts a self-contained snippet (see [`discover_snippet`]) as
/// `void NAME(GuestContext *ctx)`. Reaching `va + code.len()` returns; all
/// flags are live there. The name lets several snippets at the same `va`
/// (difftest cases) share one C file.
pub fn lift_snippet_named(
    code: &[u8],
    va: u32,
    name: &str,
    cx: &LiftCtx,
) -> Result<String, LiftError> {
    emit_function(&discover_snippet(code, va), name, true, cx)
}

fn emit_function(
    f: &Function,
    name: &str,
    live_out: bool,
    cx: &LiftCtx,
) -> Result<String, LiftError> {
    let entry = f
        .blocks
        .get(&f.start)
        .ok_or(LiftError::NoEntryBlock(f.start))?;
    let live = liveness::analyze(f, live_out);
    let order: Vec<&Block> = std::iter::once(entry)
        .chain(f.blocks.values().filter(|b| b.start != f.start))
        .collect();

    let mut targets = BTreeSet::new();
    let mut bodies = Vec::with_capacity(order.len());
    for (k, b) in order.iter().enumerate() {
        let mut s = String::new();
        for i in &b.insts {
            if !is_branch(i) {
                lift_inst(&mut s, i, live.live_after(i.ip() as u32), cx);
            }
        }
        let next = order.get(k + 1).map(|n| n.start);
        let mut goto = |to: u32, s: &mut String| -> Result<(), LiftError> {
            if !f.blocks.contains_key(&to) {
                return Err(LiftError::MissingBlock { from: b.start, to });
            }
            if next != Some(to) {
                targets.insert(to);
                let _ = writeln!(s, "  goto L_{to:08x};");
            }
            Ok(())
        };
        match &b.term {
            Terminator::Fallthrough(t) | Terminator::Jump(t) => goto(*t, &mut s)?,
            Terminator::Exit => s.push_str("  return;\n"),
            Terminator::Halt => {
                match b.insts.last() {
                    // A halting instruction (hlt, int3, ud2) already emitted
                    // its own uc2_unimpl.
                    Some(i) if !is_branch(i) && halts(i) => {}
                    // A branch out of a snippet.
                    Some(i) if is_branch(i) => unimpl_inst(&mut s, i, cx),
                    // Decoding stopped here.
                    last => {
                        let at = last.map_or(b.start, |i| i.next_ip32());
                        unimpl(&mut s, at, "Halt", cx);
                    }
                }
                s.push_str("  return;\n");
            }
            Terminator::Branch { .. }
            | Terminator::Switch { .. }
            | Terminator::Ret { .. }
            | Terminator::TailCall(_)
            | Terminator::IndirectJump => {
                match b.insts.last() {
                    Some(i) if is_branch(i) => unimpl_inst(&mut s, i, cx),
                    // A tail call by falling into another function.
                    last => {
                        let at = last.map_or(b.start, |i| i.next_ip32());
                        unimpl(&mut s, at, "TailCall", cx);
                    }
                }
                s.push_str("  return;\n");
            }
        }
        bodies.push(s);
    }

    let mut out = format!("void {name}(GuestContext *ctx) {{\n  (void)ctx;\n");
    for (b, body) in order.iter().zip(&bodies) {
        if targets.contains(&b.start) {
            let _ = writeln!(out, "L_{:08x}:", b.start);
        }
        out.push_str(body);
    }
    out.push_str("}\n");
    Ok(out)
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
fn lift_inst(out: &mut String, i: &Instruction, live: Flags, cx: &LiftCtx) {
    let _ = writeln!(out, "  /* {:08x}: {i} */", i.ip() as u32);
    let body = match i.mnemonic() {
        Mnemonic::Nop => Some(String::new()),
        Mnemonic::Mov => lift_mov(i),
        Mnemonic::Add => lift_add(i, live),
        _ => None,
    };
    match body {
        Some(b) => out.push_str(&b),
        None => unimpl_inst(out, i, cx),
    }
}

fn lift_mov(i: &Instruction) -> Option<String> {
    let w = operand::bits(i, 0)?;
    let src = operand::read(i, 1, w)?;
    Some(format!("  {}\n", operand::write(i, 0, w, &src)?))
}

fn lift_add(i: &Instruction, live: Flags) -> Option<String> {
    let w = operand::bits(i, 0)?;
    let (a, b) = (operand::read(i, 0, w)?, operand::read(i, 1, w)?);
    let t = operand::ctype(w);
    let sum = if w == 32 {
        "a + b".to_string()
    } else {
        format!("({t})(a + b)")
    };
    let mut s = format!("  {{\n    {t} a = {a}, b = {b}, r = {sum};\n");
    s += &format!("    {}\n", operand::write(i, 0, w, "r")?);
    s += &flags::assign(live, &flags::add(w), "    ");
    s += "  }\n";
    Some(s)
}
