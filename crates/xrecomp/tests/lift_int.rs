//! Text-level checks of the integer lifting (behaviour is difftested in
//! `crates/difftest/tests/int.rs`).

use iced_x86::code_asm::*;
use xrecomp::lift::{LiftCtx, lift_snippet, lift_snippet_named};

const VA: u32 = 0x0030_0000;

fn lift(f: impl FnOnce(&mut CodeAssembler) -> Result<(), IcedError>) -> String {
    let mut a = CodeAssembler::new(32).unwrap();
    f(&mut a).unwrap();
    lift_snippet(&a.assemble(VA as u64).unwrap(), VA).unwrap()
}

/// The C emitted for the instruction at `addr` (up to the next comment).
fn inst(c: &str, addr: u32) -> &str {
    let start = c
        .find(&format!("/* {addr:08x}:"))
        .unwrap_or_else(|| panic!("no instruction at {addr:#x}: {c}"));
    let rest = &c[start + 3..];
    let end = rest.find("/* ").unwrap_or(rest.len());
    &rest[..end]
}

#[test]
fn shift_by_cl_guards_its_flag_updates() {
    let c = lift(|a| a.shl(eax, cl));
    assert!(
        c.contains("unsigned n = (uint8_t)ctx->r[ECX] & 31u;"),
        "{c}"
    );
    let guard = c.find("if (n) {").expect("guarded update");
    for f in ["ctx->cf =", "ctx->zf =", "ctx->r[EAX] ="] {
        assert!(c.find(f).unwrap() > guard, "{f} not inside if (n): {c}");
    }
    // Same for rotates and double shifts.
    for c in [lift(|a| a.rcr(dx, cl)), lift(|a| a.shrd(eax, edx, cl))] {
        assert!(c.contains("if (n) {"), "{c}");
    }
}

#[test]
fn shift_by_immediate_is_unconditional_and_zero_count_is_empty() {
    let c = lift(|a| a.sar(eax, 3));
    assert!(!c.contains("if (n)"), "{c}");
    assert!(c.contains("ctx->cf ="), "{c}");
    // OF only for a count of 1.
    assert!(!c.contains("ctx->of ="), "{c}");
    assert!(lift(|a| a.sar(eax, 1)).contains("ctx->of = 0;"));
    // A masked count of 0 is a no-op.
    for c in [lift(|a| a.shl(eax, 32)), lift(|a| a.shld(eax, edx, 0))] {
        // (The entry safepoint poll reads ctx->preempt.)
        let body = c.replace(xrecomp::lift::SAFEPOINT, "");
        assert!(!body.contains("ctx->"), "{c}");
    }
}

#[test]
fn dead_flags_emit_nothing() {
    // Only the second add's flags are live (at the exit).
    let c = lift(|a| {
        a.add(eax, 1)?;
        a.add(eax, 2)
    });
    let first = inst(&c, VA);
    assert!(first.contains("ctx->r[EAX] = r;"), "{c}");
    assert!(
        !first.contains("ctx->cf") && !first.contains("ctx->zf"),
        "{c}"
    );
    assert_eq!(c.matches("ctx->zf =").count(), 1, "{c}");
    // A cmp whose flags are all dead emits nothing at all.
    let c = lift(|a| {
        a.cmp(eax, ecx)?;
        a.sub(edx, edx)
    });
    assert!(!inst(&c, VA).contains('{'), "{c}");
    // inc preserves CF, so a CF-dependent adc keeps the earlier CF live.
    let c = lift(|a| {
        a.add(eax, ecx)?;
        a.inc(edx)?;
        a.adc(esi, 0)
    });
    assert!(inst(&c, VA).contains("ctx->cf ="), "{c}");
    assert!(!inst(&c, VA + 2).contains("ctx->cf"), "{c}");
}

#[test]
fn divide_checks_before_dividing() {
    let c = lift(|a| a.idiv(ecx));
    let check = c
        .find("{ uc2_unimpl(ctx, 0x00300000u, \"divide error\"); return; }")
        .expect("divide error check");
    assert!(c.contains("INT64_MIN"), "{c}");
    assert!(c.rfind("n / d").unwrap() > check, "{c}");
    // The check is not an unimplemented instruction.
    let mut a = CodeAssembler::new(32).unwrap();
    a.div(cl).unwrap();
    let lcx = LiftCtx::default();
    lift_snippet_named(&a.assemble(VA as u64).unwrap(), VA, "f", &lcx).unwrap();
    assert!(lcx.unimpl.borrow().is_empty());
}

#[test]
fn unsupported_forms_fall_back_to_unimpl() {
    for (bytes, what) in [
        // enter 8, 1 with a 16-bit operand size
        (vec![0x66, 0xC8, 0x08, 0x00, 0x01], "Enter"),
        // bswap ax (undefined)
        (vec![0x66, 0x0F, 0xC8], "Bswap"),
        // lea eax, [bx+si] (16-bit addressing)
        (vec![0x67, 0x8D, 0x00], "Lea"),
        // push ds
        (vec![0x1E], "Push"),
    ] {
        let lcx = LiftCtx::default();
        let c = lift_snippet_named(&bytes, VA, "f", &lcx).unwrap();
        assert!(c.contains(&format!("\"{what}\"")), "{c}");
        assert_eq!(lcx.unimpl.borrow().get(what), Some(&1), "{c}");
    }
}

#[test]
fn lea_ignores_the_segment_and_setcc_uses_cond_expr() {
    let c = lift(|a| a.lea(eax, dword_ptr(ecx + 4).fs()));
    assert!(
        c.contains("ctx->r[EAX] = (uint32_t)(ctx->r[ECX] + 0x4u);"),
        "{c}"
    );
    let c = lift(|a| a.setg(al));
    let g = xrecomp::lift::cond::cond_expr(iced_x86::ConditionCode::g).unwrap();
    assert!(c.contains(g), "{c}");
}
