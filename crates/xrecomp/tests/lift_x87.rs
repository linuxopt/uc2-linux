//! Text-level checks of the x87 lifting: coverage of the Task 13 mnemonic
//! list and the forms left to `uc2_unimpl`. Behaviour is difftested in
//! `crates/difftest/tests/x87.rs`.

use iced_x86::code_asm::*;
use xrecomp::lift::{LiftCtx, lift_snippet_named};

const VA: u32 = 0x0030_0000;

fn lift(f: impl FnOnce(&mut CodeAssembler) -> Result<(), IcedError>) -> (String, Vec<String>) {
    let mut a = CodeAssembler::new(32).unwrap();
    f(&mut a).unwrap();
    let bytes = a.assemble(VA as u64).unwrap();
    let lcx = LiftCtx::default();
    let c = lift_snippet_named(&bytes, VA, "f", &lcx).unwrap();
    let unimpl = lcx.unimpl.borrow().keys().cloned().collect();
    (c, unimpl)
}

#[test]
fn every_listed_mnemonic_is_lifted() {
    let (c, unimpl) = lift(|a| {
        let m32 = dword_ptr(ebx + 8);
        let m64 = qword_ptr(ebx + 8);
        let m80 = tword_ptr(ebx + 8);
        let m16 = word_ptr(ebx + 8);
        a.fld(m32)?;
        a.fld(m64)?;
        a.fld(m80)?;
        a.fld(st1)?;
        a.fild(m16)?;
        a.fild(m32)?;
        a.fild(m64)?;
        a.fst(m32)?;
        a.fst(st2)?;
        a.fstp(m64)?;
        a.fstp(m80)?;
        a.fstp(st1)?;
        a.fist(m16)?;
        a.fist(m32)?;
        a.fistp(m16)?;
        a.fistp(m32)?;
        a.fistp(m64)?;
        a.fxch(st0, st3)?;
        a.fadd(m32)?;
        a.fadd_2(st0, st1)?;
        a.faddp(st1, st0)?;
        a.fiadd(m16)?;
        a.fsub(m64)?;
        a.fsubp(st1, st0)?;
        a.fisub(m32)?;
        a.fsubr(m32)?;
        a.fsubrp(st2, st0)?;
        a.fisubr(m16)?;
        a.fmul(m64)?;
        a.fmulp(st1, st0)?;
        a.fimul(m32)?;
        a.fdiv(m32)?;
        a.fdivp(st1, st0)?;
        a.fidiv(m16)?;
        a.fdivr_2(st1, st0)?;
        a.fdivrp(st1, st0)?;
        a.fidivr(m32)?;
        a.fchs()?;
        a.fabs()?;
        a.fsqrt()?;
        a.frndint()?;
        a.fscale()?;
        a.fprem()?;
        a.fprem1()?;
        a.fxtract()?;
        a.fsin()?;
        a.fcos()?;
        a.fsincos()?;
        a.fptan()?;
        a.fpatan()?;
        a.fyl2x()?;
        a.fyl2xp1()?;
        a.f2xm1()?;
        a.fcom(m32)?;
        a.fcom_2(st0, st2)?;
        a.fcomp(m64)?;
        a.fcompp()?;
        a.fucom(st0, st1)?;
        a.fucomp(st0, st1)?;
        a.fucompp()?;
        a.ficom(m16)?;
        a.ficomp(m32)?;
        a.fcomi(st0, st1)?;
        a.fcomip(st0, st1)?;
        a.fucomi(st0, st1)?;
        a.fucomip(st0, st1)?;
        a.ftst()?;
        a.fxam()?;
        a.fld1()?;
        a.fldz()?;
        a.fldpi()?;
        a.fldl2e()?;
        a.fldl2t()?;
        a.fldlg2()?;
        a.fldln2()?;
        a.fnstsw(ax)?;
        a.fnstsw(m16)?;
        a.fnstcw(m16)?;
        a.fldcw(m16)?;
        a.fnclex()?;
        a.fninit()?;
        a.wait()?;
        a.ffree(st4)?;
        a.fnstenv(ptr(ebx))?;
        a.fldenv(ptr(ebx))?;
        a.fnsave(ptr(ebx))?;
        a.frstor(ptr(ebx))?;
        a.fcmovb(st0, st1)?;
        a.fcmove(st0, st1)?;
        a.fcmovbe(st0, st1)?;
        a.fcmovu(st0, st1)?;
        a.fcmovnb(st0, st1)?;
        a.fcmovne(st0, st1)?;
        a.fcmovnbe(st0, st1)?;
        a.fcmovnu(st0, st1)
    });
    assert!(unimpl.is_empty(), "unimpl: {unimpl:?}\n{c}");
    // m32/m64 operands use the host instruction on memory; integers are C.
    assert!(
        c.contains(
            "UC2_ST(ctx, 0) = uc2_fpu_fadd_m32(UC2_ST(ctx, 0), (uint32_t)(ctx->r[EBX] + 0x8u));"
        ),
        "{c}"
    );
    assert!(
        c.contains("UC2_ST(ctx, 0) = UC2_ST(ctx, 0) + (long double)(int16_t)M16("),
        "{c}"
    );
}

#[test]
fn sse3_and_bcd_forms_stay_unimplemented() {
    let (_, unimpl) = lift(|a| {
        a.fisttp(dword_ptr(ebx))?;
        a.fbld(tword_ptr(ebx))?;
        a.fbstp(tword_ptr(ebx))
    });
    assert_eq!(unimpl, ["Fbld", "Fbstp", "Fisttp"]);
}

#[test]
fn fcomi_assigns_only_live_flags() {
    // xor redefines every flag: fcomi's are dead but the compare (and its
    // exceptions) stays.
    let (c, _) = lift(|a| {
        a.fcomi(st0, st1)?;
        a.xor(eax, eax)
    });
    assert!(c.contains("w = uc2_fpu_fcom("), "{c}");
    assert!(c.contains("(void)w;"), "{c}");
    assert!(!c.contains("ctx->zf = (w"), "{c}");
    // je after fucomip reads ZF only (both paths then redefine all flags).
    let (c, _) = lift(|a| {
        let mut l = a.create_label();
        a.fucomip(st0, st1)?;
        a.je(l)?;
        a.xor(eax, eax)?;
        a.set_label(&mut l)?;
        a.xor(ecx, ecx)
    });
    assert!(c.contains("ctx->zf = (w >> 14) & 1;"), "{c}");
    assert!(!c.contains("ctx->cf = (w"), "{c}");
}
