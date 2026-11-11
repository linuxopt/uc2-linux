//! Control flow: `call` instructions (inside blocks) and block terminators.
//!
//! C shapes (`RET`/`T` are `0x%08xu` literals):
//! * `call T` → `ctx->r[ESP] -= 4; M32(ctx->r[ESP]) = RET; f_T(ctx);`, then
//!   with [`LiftCtx::check_ret`]
//!   `if (ctx->eip != RET) uc2_ret_mismatch(ctx, RET, ctx->eip);`. A target
//!   that is not a function of the program (or any target in a snippet)
//!   calls `uc2_call_indirect(ctx, T)` instead and is counted under
//!   "call to unknown function".
//! * `call [K]` with `K` a [`LiftCtx::kernel_slots`] key → push +
//!   `uc2_kernel_call(ctx, ORD);` (no return check: the kernel is host code).
//!   `K` inside [`LiftCtx::kernel_thunk`] but not a key → `uc2_unimpl(..,
//!   "kernel slot")`. Loads from slots stay ordinary loads.
//! * Other `call r/m32` → `uint32_t t = <target>;` (evaluated before the
//!   push, which matters for `call [esp+…]`), push,
//!   `uc2_call_indirect(ctx, t);`, return check.
//! * `ret`/`ret n` → `ctx->eip = M32(ctx->r[ESP]); ctx->r[ESP] += 4+n; return;`
//! * jcc → `if (<cond>) goto L_taken;`; `loop`/`loope`/`loopne` decrement
//!   ECX (no flags) and test it (and ZF); `jecxz` tests ECX.
//! * `TailCall(T)` → `f_T(ctx); return;`; `IndirectJump` →
//!   `uc2_jump_indirect(ctx, <target>); return;` (`jmp [slot]` →
//!   `uc2_kernel_call(ctx, ORD); return;`, the return address being on the
//!   stack already).
//! * Far jumps (segments are flat): `jmp far sel:off` is a `Jump` (or
//!   `TailCall`) to the offset, preceded by `uc2_privileged(ctx, addr,
//!   "Jmp_ptr1632");`; `jmp far m16:32` → `uc2_privileged(ctx, addr,
//!   "Jmp_m1632"); uc2_jump_indirect(ctx, M32(<ea>)); return;`.
//! * `Switch` → `switch (<index register>) { case k: goto L_t; …
//!   default: uc2_unimpl(.., "switch out of range"); return; }`. The index
//!   register at the `jmp` already holds the byte-table value of a
//!   two-level switch, and the bound check's default is the preceding `ja`
//!   edge, so the C `default` is unreachable for a bounded table (it is not
//!   counted as unimplemented).
//! * `Halt` → `uc2_unimpl(ctx, addr, "halt"); return;` (unless the halting
//!   instruction already emitted its own call: `hlt`'s `uc2_privileged`,
//!   a standalone `int3`'s `uc2_interrupt`, `ud2`'s `uc2_unimpl`).

use super::operand::{self, reg_read};
use super::{LiftCtx, LiftError, unimpl, unimpl_inst};
use crate::discover::{Block, Function, Program, Terminator};
use iced_x86::{Code, FlowControl, Instruction, Mnemonic, OpKind, Register};
use std::collections::{BTreeMap, BTreeSet};
use std::fmt::Write as _;

/// Kernel import slots of an XBE: slot `i` at `kernel_thunk + 4*i` holds
/// ordinal `kernel_imports[i]`.
pub fn kernel_slots_from_xbe(x: &xbe::Xbe) -> BTreeMap<u32, u32> {
    x.kernel_imports
        .iter()
        .enumerate()
        .map(|(i, &ord)| (x.kernel_thunk.wrapping_add(4 * i as u32), ord))
        .collect()
}

/// Declarations `void f_%08x(GuestContext *ctx);` of every function of `p`
/// that `f` calls directly or tail-calls, sorted, without `f` itself. The
/// output of [`super::lift_function`] compiles given these and `guest.h`.
pub fn prototypes(p: &Program, f: &Function) -> Vec<String> {
    let mut callees = BTreeSet::new();
    for b in f.blocks.values() {
        for i in &b.insts {
            if i.code() == Code::Call_rel32_32 {
                callees.insert(i.near_branch32());
            }
        }
        if let Terminator::TailCall(t) = b.term {
            callees.insert(t);
        }
    }
    callees
        .into_iter()
        .filter(|&t| t != f.start && p.functions.contains_key(&t))
        .map(|t| format!("void f_{t:08x}(GuestContext *ctx);"))
        .collect()
}

/// The absolute address `K` of a `[K]` operand (no base, index or segment
/// override other than DS).
fn absolute_mem(i: &Instruction) -> Option<u32> {
    (i.op0_kind() == OpKind::Memory
        && i.memory_base() == Register::None
        && i.memory_index() == Register::None
        && i.memory_segment() == Register::DS)
        .then(|| i.memory_displacement32())
}

enum Slot {
    Kernel(u32),
    Unknown,
}

/// Whether the `[K]` operand of `i` names a kernel thunk slot.
fn kernel_slot(i: &Instruction, cx: &LiftCtx) -> Option<Slot> {
    let k = absolute_mem(i)?;
    match cx.kernel_slots.get(&k) {
        Some(&ord) => Some(Slot::Kernel(ord)),
        None if cx.kernel_thunk.contains(&k) => Some(Slot::Unknown),
        None => None,
    }
}

fn push_ret(out: &mut String, ind: &str, ret: u32) {
    let _ = writeln!(out, "{ind}ctx->r[ESP] -= 4;");
    let _ = writeln!(out, "{ind}M32(ctx->r[ESP]) = 0x{ret:08x}u;");
}

fn check_ret(out: &mut String, ret: u32, cx: &LiftCtx) {
    if cx.check_ret {
        let _ = writeln!(
            out,
            "  if (ctx->eip != 0x{ret:08x}u) uc2_ret_mismatch(ctx, 0x{ret:08x}u, ctx->eip);"
        );
    }
}

/// Appends the C for a `call`; `false` for an unsupported form.
pub(super) fn call(out: &mut String, i: &Instruction, p: Option<&Program>, cx: &LiftCtx) -> bool {
    let ret = i.next_ip32();
    match i.code() {
        Code::Call_rel32_32 => {
            let t = i.near_branch32();
            push_ret(out, "  ", ret);
            if p.is_some_and(|p| p.functions.contains_key(&t)) {
                let _ = writeln!(out, "  f_{t:08x}(ctx);");
            } else {
                let _ = writeln!(out, "  uc2_call_indirect(ctx, 0x{t:08x}u);");
                count(cx, "call to unknown function");
            }
            check_ret(out, ret, cx);
            true
        }
        Code::Call_rm32 => {
            match kernel_slot(i, cx) {
                Some(Slot::Kernel(ord)) => {
                    push_ret(out, "  ", ret);
                    let _ = writeln!(out, "  uc2_kernel_call(ctx, {ord});");
                    return true;
                }
                Some(Slot::Unknown) => {
                    unimpl(out, i.ip32(), "kernel slot", cx);
                    return true;
                }
                None => {}
            }
            let Some(t) = operand::read(i, 0, 32) else {
                return false;
            };
            out.push_str("  {\n");
            let _ = writeln!(out, "    uint32_t t = {t};");
            push_ret(out, "    ", ret);
            out.push_str("    uc2_call_indirect(ctx, t);\n  }\n");
            check_ret(out, ret, cx);
            true
        }
        _ => false,
    }
}

fn count(cx: &LiftCtx, what: &str) {
    *cx.unimpl.borrow_mut().entry(what.to_string()).or_default() += 1;
}

/// `(statement before the test, condition)` of a conditional branch.
fn branch_cond(i: &Instruction) -> Option<(Option<&'static str>, String)> {
    let dec = Some("ctx->r[ECX] -= 1;");
    Some(match i.code() {
        Code::Loop_rel8_32_ECX => (dec, "ctx->r[ECX] != 0".into()),
        Code::Loope_rel8_32_ECX => (dec, "ctx->r[ECX] != 0 && ctx->zf".into()),
        Code::Loopne_rel8_32_ECX => (dec, "ctx->r[ECX] != 0 && !ctx->zf".into()),
        Code::Jecxz_rel8_32 => (None, "ctx->r[ECX] == 0".into()),
        _ if i.flow_control() == FlowControl::ConditionalBranch
            && i.op0_kind() == OpKind::NearBranch32
            && !matches!(
                i.mnemonic(),
                Mnemonic::Loop
                    | Mnemonic::Loope
                    | Mnemonic::Loopne
                    | Mnemonic::Jcxz
                    | Mnemonic::Jecxz
            ) =>
        {
            (
                None,
                super::cond::cond_expr(i.condition_code())?.to_string(),
            )
        }
        _ => return None,
    })
}

/// Lowers `b`'s terminator. `next` is the block emitted after `b`; every
/// `goto` target is added to `targets` (those blocks get labels).
pub(super) fn terminator(
    out: &mut String,
    f: &Function,
    b: &Block,
    p: Option<&Program>,
    next: Option<u32>,
    targets: &mut BTreeSet<u32>,
    cx: &LiftCtx,
) -> Result<(), LiftError> {
    let exists = |to: u32| match f.blocks.contains_key(&to) {
        true => Ok(()),
        false => Err(LiftError::MissingBlock { from: b.start, to }),
    };
    let mut label = |to: u32| -> Result<String, LiftError> {
        exists(to)?;
        targets.insert(to);
        Ok(format!("L_{to:08x}"))
    };
    let last = b.insts.last().filter(|i| super::is_branch(i));
    if let Some(i) = last.filter(|i| matches!(i.code(), Code::Jmp_ptr1632 | Code::Jmp_m1632)) {
        let _ = writeln!(
            out,
            "  uc2_privileged(ctx, 0x{:08x}u, \"{:?}\");",
            i.ip32(),
            i.code()
        );
    }
    match &b.term {
        Terminator::Fallthrough(t) | Terminator::Jump(t) => {
            exists(*t)?;
            if next != Some(*t) {
                let _ = writeln!(out, "  goto {};", label(*t)?);
            }
        }
        Terminator::Exit => out.push_str("  return;\n"),
        Terminator::Branch { taken, not_taken } => {
            match last.and_then(|i| Some((i, branch_cond(i)?))) {
                Some((_, (pre, cond))) => {
                    if let Some(s) = pre {
                        let _ = writeln!(out, "  {s}");
                    }
                    let _ = writeln!(out, "  if ({cond}) goto {};", label(*taken)?);
                    exists(*not_taken)?;
                    if next != Some(*not_taken) {
                        let _ = writeln!(out, "  goto {};", label(*not_taken)?);
                    }
                }
                None => unsupported(out, b, cx),
            }
        }
        Terminator::Switch { table, targets: tab } => {
            let jmp = last.filter(|i| i.code() == Code::Jmp_rm32 && i.memory_index_scale() == 4);
            let Some(index) = jmp.and_then(|i| reg_read(i.memory_index())) else {
                unsupported(out, b, cx);
                return Ok(());
            };
            // The case of targets[0]: 0, or negative for a table that starts
            // below the displacement.
            let disp = jmp.map_or(*table, |i| i.memory_displacement32());
            let first = (table.wrapping_sub(disp) as i32) / 4;
            let _ = writeln!(out, "  switch ({index}) {{");
            for (k, &t) in tab.iter().enumerate() {
                let case = first.wrapping_add(k as i32) as u32;
                let _ = writeln!(out, "  case {case}u: goto {};", label(t)?);
            }
            let _ = writeln!(
                out,
                "  default: uc2_unimpl(ctx, 0x{:08x}u, \"switch out of range\"); return;\n  }}",
                jmp.map_or(b.start, |i| i.ip32())
            );
        }
        Terminator::Ret { .. } => match last.map(|i| (i, i.code())) {
            Some((i, Code::Retnd | Code::Retnd_imm16)) => {
                let n = if i.op_count() > 0 { i.immediate16() } else { 0 };
                out.push_str("  ctx->eip = M32(ctx->r[ESP]);\n");
                let _ = writeln!(out, "  ctx->r[ESP] += {};", 4 + n as u32);
                out.push_str("  return;\n");
            }
            _ => unsupported(out, b, cx),
        },
        Terminator::TailCall(t) => {
            if p.is_some_and(|p| p.functions.contains_key(t)) {
                let _ = writeln!(out, "  f_{t:08x}(ctx);");
            } else {
                let _ = writeln!(out, "  uc2_jump_indirect(ctx, 0x{t:08x}u);");
                count(cx, "call to unknown function");
            }
            out.push_str("  return;\n");
        }
        Terminator::IndirectJump => {
            match last.filter(|i| matches!(i.code(), Code::Jmp_rm32 | Code::Jmp_m1632)) {
                // The far pointer's offset is its first dword.
                Some(i) if i.code() == Code::Jmp_m1632 => {
                    match operand::ea(i) {
                        Some(a) => {
                            let _ = writeln!(out, "  uc2_jump_indirect(ctx, M32({a}));");
                        }
                        None => unimpl_inst(out, i, cx),
                    }
                    out.push_str("  return;\n");
                }
                Some(i) => {
                    match kernel_slot(i, cx) {
                        Some(Slot::Kernel(ord)) => {
                            let _ = writeln!(out, "  uc2_kernel_call(ctx, {ord});");
                        }
                        Some(Slot::Unknown) => unimpl(out, i.ip32(), "kernel slot", cx),
                        None => match operand::read(i, 0, 32) {
                            Some(t) => {
                                let _ = writeln!(out, "  uc2_jump_indirect(ctx, {t});");
                            }
                            None => unimpl_inst(out, i, cx),
                        },
                    }
                    out.push_str("  return;\n");
                }
                None => unsupported(out, b, cx),
            }
        }
        Terminator::Halt => {
            match b.insts.last() {
                // A halting instruction already emitted its own call
                // (hlt: uc2_privileged; int3: uc2_interrupt; ud2: uc2_unimpl).
                Some(i) if !super::is_branch(i) && super::halts(i) => {}
                // A branch out of a snippet.
                Some(i) if super::is_branch(i) => unimpl_inst(out, i, cx),
                // Decoding stopped here.
                l => unimpl(out, l.map_or(b.start, |i| i.next_ip32()), "halt", cx),
            }
            out.push_str("  return;\n");
        }
    }
    Ok(())
}

/// A terminator whose instruction form is not supported.
fn unsupported(out: &mut String, b: &Block, cx: &LiftCtx) {
    match b.insts.last() {
        Some(i) => unimpl_inst(out, i, cx),
        None => unimpl(out, b.start, "terminator", cx),
    }
    out.push_str("  return;\n");
}
