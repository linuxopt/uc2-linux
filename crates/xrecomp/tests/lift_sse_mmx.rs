//! Text-level checks of the SSE1/MMX lifting: coverage of the Task 14
//! mnemonic lists and the (SSE2) forms left to `uc2_unimpl`. Behaviour is
//! difftested in `crates/difftest/tests/sse_mmx.rs`.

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
fn every_listed_sse_mnemonic_is_lifted() {
    let (c, unimpl) = lift(|a| {
        let m128 = || xmmword_ptr(ebx + 16);
        let m64 = || qword_ptr(ebx + 8);
        let m32 = || dword_ptr(ebx + 4);
        a.movaps(xmm0, xmm1)?;
        a.movaps(xmm0, m128())?;
        a.movaps(m128(), xmm2)?;
        a.movups(xmm0, m128())?;
        a.movups(m128(), xmm2)?;
        a.movss(xmm0, xmm1)?;
        a.movss(xmm0, m32())?;
        a.movss(m32(), xmm3)?;
        a.movlps(xmm0, m64())?;
        a.movlps(m64(), xmm0)?;
        a.movhps(xmm0, m64())?;
        a.movhps(m64(), xmm0)?;
        a.movlhps(xmm0, xmm1)?;
        a.movhlps(xmm0, xmm1)?;
        a.movmskps(eax, xmm1)?;
        a.addps(xmm0, xmm1)?;
        a.addss(xmm0, m32())?;
        a.subps(xmm0, m128())?;
        a.subss(xmm0, xmm1)?;
        a.mulps(xmm0, xmm1)?;
        a.mulss(xmm0, xmm1)?;
        a.divps(xmm0, xmm1)?;
        a.divss(xmm0, xmm1)?;
        a.sqrtps(xmm0, xmm1)?;
        a.sqrtss(xmm0, xmm1)?;
        a.rcpps(xmm0, xmm1)?;
        a.rcpss(xmm0, xmm1)?;
        a.rsqrtps(xmm0, xmm1)?;
        a.rsqrtss(xmm0, m32())?;
        a.maxps(xmm0, xmm1)?;
        a.maxss(xmm0, xmm1)?;
        a.minps(xmm0, xmm1)?;
        a.minss(xmm0, xmm1)?;
        a.cmpps(xmm0, xmm1, 3u32)?;
        a.cmpss(xmm0, m32(), 5u32)?;
        a.comiss(xmm0, xmm1)?;
        a.ucomiss(xmm0, m32())?;
        a.andps(xmm0, xmm1)?;
        a.andnps(xmm0, xmm1)?;
        a.orps(xmm0, m128())?;
        a.xorps(xmm0, xmm0)?;
        a.shufps(xmm0, xmm1, 0x1Bu32)?;
        a.unpcklps(xmm0, xmm1)?;
        a.unpckhps(xmm0, xmm1)?;
        a.cvtpi2ps(xmm0, mm1)?;
        a.cvtpi2ps(xmm0, m64())?;
        a.cvtsi2ss(xmm0, eax)?;
        a.cvtsi2ss(xmm0, m32())?;
        a.cvtps2pi(mm0, xmm1)?;
        a.cvttps2pi(mm0, m64())?;
        a.cvtss2si(eax, xmm1)?;
        a.cvttss2si(eax, m32())?;
        a.ldmxcsr(m32())?;
        a.stmxcsr(m32())?;
        a.prefetchnta(byte_ptr(ebx))?;
        a.prefetcht0(byte_ptr(ebx))?;
        a.prefetcht1(byte_ptr(ebx))?;
        a.prefetcht2(byte_ptr(ebx))?;
        a.sfence()?;
        a.movntps(m128(), xmm1)?;
        a.movntq(m64(), mm1)?;
        a.maskmovq(mm0, mm1)?;
        a.pshufw(mm0, mm1, 0x1Bu32)?;
        a.pextrw(eax, mm1, 2u32)?;
        a.pinsrw(mm0, eax, 1u32)?;
        a.pinsrw(mm0, word_ptr(ebx), 3u32)?;
        a.pmovmskb(eax, mm1)?;
        a.pminub(mm0, mm1)?;
        a.pmaxub(mm0, m64())?;
        a.pminsw(mm0, mm1)?;
        a.pmaxsw(mm0, mm1)?;
        a.pavgb(mm0, mm1)?;
        a.pavgw(mm0, mm1)?;
        a.psadbw(mm0, mm1)?;
        a.pmulhuw(mm0, mm1)
    });
    assert!(unimpl.is_empty(), "unimpl: {unimpl:?}\n{c}");
    // Arithmetic is the host instruction on register values.
    assert!(
        c.contains("uc2_xmm_st(ctx, 0, uc2_sse_addps(uc2_xmm_ld(ctx, 0), uc2_xmm_ld(ctx, 1)));"),
        "{c}"
    );
    // 128-bit operands are alignment-checked except for movups.
    assert!(c.contains("uc2_sse_align16(ctx, "), "{c}");
}

#[test]
fn every_listed_mmx_mnemonic_is_lifted() {
    let (c, unimpl) = lift(|a| {
        let m64 = || qword_ptr(ebx + 8);
        a.movd(mm0, eax)?;
        a.movd(mm0, dword_ptr(ebx))?;
        a.movd(eax, mm1)?;
        a.movd(dword_ptr(ebx), mm1)?;
        a.movq(mm0, mm1)?;
        a.movq(mm0, m64())?;
        a.movq(m64(), mm1)?;
        a.packsswb(mm0, mm1)?;
        a.packssdw(mm0, m64())?;
        a.packuswb(mm0, mm1)?;
        a.punpcklbw(mm0, dword_ptr(ebx))?;
        a.punpcklwd(mm0, mm1)?;
        a.punpckldq(mm0, mm1)?;
        a.punpckhbw(mm0, mm1)?;
        a.punpckhwd(mm0, m64())?;
        a.punpckhdq(mm0, mm1)?;
        a.paddb(mm0, mm1)?;
        a.paddw(mm0, mm1)?;
        a.paddd(mm0, mm1)?;
        a.paddsb(mm0, mm1)?;
        a.paddsw(mm0, mm1)?;
        a.paddusb(mm0, mm1)?;
        a.paddusw(mm0, mm1)?;
        a.psubb(mm0, mm1)?;
        a.psubw(mm0, mm1)?;
        a.psubd(mm0, mm1)?;
        a.psubsb(mm0, mm1)?;
        a.psubsw(mm0, mm1)?;
        a.psubusb(mm0, mm1)?;
        a.psubusw(mm0, mm1)?;
        a.pmullw(mm0, mm1)?;
        a.pmulhw(mm0, mm1)?;
        a.pmaddwd(mm0, mm1)?;
        a.pand(mm0, mm1)?;
        a.pandn(mm0, mm1)?;
        a.por(mm0, mm1)?;
        a.pxor(mm0, mm1)?;
        a.pcmpeqb(mm0, mm1)?;
        a.pcmpeqw(mm0, mm1)?;
        a.pcmpeqd(mm0, mm1)?;
        a.pcmpgtb(mm0, mm1)?;
        a.pcmpgtw(mm0, mm1)?;
        a.pcmpgtd(mm0, mm1)?;
        a.psllw(mm0, mm1)?;
        a.psllw(mm0, 3u32)?;
        a.pslld(mm0, m64())?;
        a.pslld(mm0, 3u32)?;
        a.psllq(mm0, mm1)?;
        a.psllq(mm0, 3u32)?;
        a.psrlw(mm0, mm1)?;
        a.psrlw(mm0, 3u32)?;
        a.psrld(mm0, mm1)?;
        a.psrld(mm0, 3u32)?;
        a.psrlq(mm0, mm1)?;
        a.psrlq(mm0, 3u32)?;
        a.psraw(mm0, mm1)?;
        a.psraw(mm0, 3u32)?;
        a.psrad(mm0, mm1)?;
        a.psrad(mm0, 3u32)?;
        a.emms()
    });
    assert!(unimpl.is_empty(), "unimpl: {unimpl:?}\n{c}");
    assert!(c.contains("uc2_mmx_enter(ctx);"), "{c}");
    assert!(c.contains("uc2_mmx_emms(ctx);"), "{c}");
}

#[test]
fn sse2_forms_stay_unimplemented() {
    // The P3 has no SSE2: the XMM integer and double forms that share
    // mnemonics with MMX/SSE1 instructions are left to uc2_unimpl.
    let (_, unimpl) = lift(|a| {
        a.paddw(xmm0, xmm1)?;
        a.movd(xmm0, eax)?;
        a.movq(xmm0, xmm1)?;
        a.movsd_2(xmm0, xmm1)?;
        a.cmpsd_3(xmm0, xmm1, 1u32)?;
        a.pavgb(xmm0, xmm1)?;
        a.pshufd(xmm0, xmm1, 0u32)?;
        a.psllw(xmm0, 3u32)?;
        a.cvtps2dq(xmm0, xmm1)?;
        a.addpd(xmm0, xmm1)
    });
    assert_eq!(
        unimpl,
        [
            "Addpd", "Cmpsd", "Cvtps2dq", "Movd", "Movq", "Movsd", "Paddw", "Pavgb", "Pshufd",
            "Psllw"
        ]
    );
}

#[test]
fn comiss_assigns_only_live_flags() {
    let (c, _) = lift(|a| {
        let mut l = a.create_label();
        a.comiss(xmm0, xmm1)?;
        a.jb(l)?;
        a.xor(eax, eax)?;
        a.set_label(&mut l)?;
        a.xor(ecx, ecx)
    });
    assert!(c.contains("ctx->cf = w & 1;"), "{c}");
    assert!(!c.contains("ctx->zf = (w"), "{c}");
}
