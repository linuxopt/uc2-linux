//! SSE1 lifting, onto the `guest.h` SSE/MMX helpers.
//!
//! Operations that depend on MXCSR (arithmetic, `sqrt rcp rsqrt min max`,
//! `cmpps/cmpss`, `comiss/ucomiss`, the conversions) are the host
//! instruction on `__m128` values (`uc2_sse_<insn>`), with the guest MXCSR
//! in the host (R40/R41); memory operands are loaded first. Data movement,
//! logic and shuffles are C on the `uc2_xmm` words. `ldmxcsr` checks the
//! reserved bits and loads the host MXCSR; `stmxcsr` stores the host's
//! (which holds the accumulated exception flags). 128-bit memory operands
//! of everything but `movups` are checked for 16-byte alignment
//! (`uc2_sse_align16`, #GP). Non-temporal stores are plain stores;
//! `sfence` and `prefetch*` are no-ops. Instructions with an MMX operand
//! (`cvtpi2ps xmm, mm`, `cvtps2pi`, `cvttps2pi`) also enter MMX state (see
//! `mmx`); the SSE1 integer instructions on MMX registers are in `mmx`.

use super::flags::{self, Template};
use super::operand::{ea, read, reg_write};
use crate::liveness::Flags;
use iced_x86::{Instruction, Mnemonic, OpKind};
use std::fmt::Write as _;

/// True for the instructions this module lowers.
pub(super) fn is_sse(i: &Instruction) -> bool {
    use Mnemonic as M;
    matches!(
        i.mnemonic(),
        M::Movaps
            | M::Movups
            | M::Movntps
            | M::Movss
            | M::Movlps
            | M::Movhps
            | M::Movlhps
            | M::Movhlps
            | M::Movmskps
            | M::Addps
            | M::Addss
            | M::Subps
            | M::Subss
            | M::Mulps
            | M::Mulss
            | M::Divps
            | M::Divss
            | M::Sqrtps
            | M::Sqrtss
            | M::Rcpps
            | M::Rcpss
            | M::Rsqrtps
            | M::Rsqrtss
            | M::Maxps
            | M::Maxss
            | M::Minps
            | M::Minss
            | M::Cmpps
            | M::Cmpss
            | M::Comiss
            | M::Ucomiss
            | M::Andps
            | M::Andnps
            | M::Orps
            | M::Xorps
            | M::Shufps
            | M::Unpcklps
            | M::Unpckhps
            | M::Cvtpi2ps
            | M::Cvtsi2ss
            | M::Cvtps2pi
            | M::Cvttps2pi
            | M::Cvtss2si
            | M::Cvttss2si
            | M::Ldmxcsr
            | M::Stmxcsr
            | M::Prefetchnta
            | M::Prefetcht0
            | M::Prefetcht1
            | M::Prefetcht2
            | M::Sfence
    )
}

/// The XMM register index of operand `op`, if it is one.
fn xmm(i: &Instruction, op: u32) -> Option<u32> {
    let r = i.op_register(op);
    (i.op_kind(op) == OpKind::Register && r.is_xmm()).then(|| r.number() as u32)
}

/// The MMX register index of operand `op`, if it is one.
pub(super) fn mm(i: &Instruction, op: u32) -> Option<u32> {
    let r = i.op_register(op);
    (i.op_kind(op) == OpKind::Register && r.is_mm()).then(|| r.number() as u32)
}

/// Statements being built for one instruction: `pre` (EA and checks) and
/// the body, wrapped in a block when there is a `pre`.
#[derive(Default)]
pub(super) struct Out {
    pre: String,
    has_ea: bool,
}

impl Out {
    /// `a`, the memory operand's address (declared once).
    pub(super) fn ea(&mut self, i: &Instruction) -> Option<&'static str> {
        if !self.has_ea {
            let _ = writeln!(self.pre, "    uint32_t a = {};", ea(i)?);
            self.has_ea = true;
        }
        Some("a")
    }

    /// `a`, checked for 16-byte alignment.
    fn ea_aligned(&mut self, i: &Instruction) -> Option<&'static str> {
        let a = self.ea(i)?;
        let _ = writeln!(
            self.pre,
            "    uc2_sse_align16(ctx, 0x{:08x}u, a);",
            i.ip32()
        );
        Some(a)
    }

    /// The statements: `body` on its own line if it is one statement
    /// without a `pre`, otherwise a block.
    pub(super) fn finish(self, body: &str) -> String {
        if self.pre.is_empty() && !body.contains('\n') {
            return format!("  {body}\n");
        }
        self.finish_block(body)
    }

    /// [`Out::finish`], always as a block (the body declares variables).
    pub(super) fn finish_block(self, body: &str) -> String {
        let mut s = String::from("  {\n");
        s += &self.pre;
        for line in body.lines() {
            let _ = writeln!(s, "    {line}");
        }
        s += "  }\n";
        s
    }
}

/// Width of an SSE source operand.
#[derive(Clone, Copy, PartialEq, Eq)]
enum W {
    /// xmm/m128, aligned.
    P128,
    /// xmm/m32 (lane 0).
    S32,
    /// xmm/m64 (lanes 0-1).
    Q64,
}

/// `__m128` C expression for source operand `op` (an XMM register or the
/// memory operand at width `w`).
fn src_ps(i: &Instruction, op: u32, w: W, o: &mut Out) -> Option<String> {
    if let Some(k) = xmm(i, op) {
        return Some(format!("uc2_xmm_ld(ctx, {k})"));
    }
    if i.op_kind(op) != OpKind::Memory {
        return None;
    }
    Some(match w {
        W::P128 => format!("uc2_ld128({})", o.ea_aligned(i)?),
        W::S32 => format!("uc2_ld32ps({})", o.ea(i)?),
        W::Q64 => format!("uc2_ld64ps({})", o.ea(i)?),
    })
}

/// `uc2_xmm` C expression for an xmm/m128 source (aligned).
fn src_x(i: &Instruction, op: u32, o: &mut Out) -> Option<String> {
    if let Some(k) = xmm(i, op) {
        return Some(format!("ctx->xmm[{k}]"));
    }
    if i.op_kind(op) != OpKind::Memory {
        return None;
    }
    Some(format!("uc2_ldx({})", o.ea_aligned(i)?))
}

/// `d = uc2_sse_<insn>(d, src)` (arithmetic, sqrt/rcp/rsqrt, min/max).
fn arith(i: &Instruction, insn: &str, w: W) -> Option<String> {
    let d = xmm(i, 0)?;
    let mut o = Out::default();
    let s = src_ps(i, 1, w, &mut o)?;
    Some(o.finish(&format!(
        "uc2_xmm_st(ctx, {d}, uc2_sse_{insn}(uc2_xmm_ld(ctx, {d}), {s}));"
    )))
}

fn cmp(i: &Instruction, insn: &str, w: W) -> Option<String> {
    let d = xmm(i, 0)?;
    let mut o = Out::default();
    let s = src_ps(i, 1, w, &mut o)?;
    let imm = i.immediate8() & 7;
    Some(o.finish(&format!(
        "uc2_xmm_st(ctx, {d}, uc2_sse_{insn}(uc2_xmm_ld(ctx, {d}), {s}, {imm}));"
    )))
}

/// comiss/ucomiss: ZF PF CF from the compare, OF SF AF cleared.
fn comi(i: &Instruction, insn: &str, live: Flags) -> Option<String> {
    let d = xmm(i, 0)?;
    let mut o = Out::default();
    let s = src_ps(i, 1, W::S32, &mut o)?;
    let t: Vec<Template> = vec![
        (Flags::CF, "w & 1".into()),
        (Flags::PF, "(w >> 2) & 1".into()),
        (Flags::ZF, "(w >> 6) & 1".into()),
        (Flags::OF, "0".into()),
        (Flags::SF, "0".into()),
        (Flags::AF, "0".into()),
    ];
    let mut body = format!("uint32_t w = uc2_sse_{insn}(uc2_xmm_ld(ctx, {d}), {s});\n");
    body += &flags::assign(live, &t, "");
    if !flags::uses(live, &t, "w") {
        body += "(void)w;\n";
    }
    Some(o.finish_block(&body))
}

/// movaps / movups / movntps (`aligned`: all but movups).
fn mov128(i: &Instruction, aligned: bool) -> Option<String> {
    let mut o = Out::default();
    let body = if i.op_kind(0) == OpKind::Memory {
        let s = xmm(i, 1)?;
        let a = if aligned { o.ea_aligned(i)? } else { o.ea(i)? };
        format!("uc2_stx({a}, ctx->xmm[{s}]);")
    } else {
        let d = xmm(i, 0)?;
        match xmm(i, 1) {
            Some(s) => format!("ctx->xmm[{d}] = ctx->xmm[{s}];"),
            None => {
                let a = if aligned { o.ea_aligned(i)? } else { o.ea(i)? };
                format!("ctx->xmm[{d}] = uc2_ldx({a});")
            }
        }
    };
    Some(o.finish(&body))
}

fn movss(i: &Instruction) -> Option<String> {
    let mut o = Out::default();
    let body = if i.op_kind(0) == OpKind::Memory {
        let s = xmm(i, 1)?;
        format!("M32({}) = ctx->xmm[{s}].u[0];", o.ea(i)?)
    } else {
        let d = xmm(i, 0)?;
        match xmm(i, 1) {
            Some(s) => format!("ctx->xmm[{d}].u[0] = ctx->xmm[{s}].u[0];"),
            // The load zeroes lanes 1-3.
            None => format!(
                "uint32_t v = M32({});\nmemset(&ctx->xmm[{d}], 0, 16);\nctx->xmm[{d}].u[0] = v;",
                o.ea(i)?
            ),
        }
    };
    Some(o.finish(&body))
}

/// movlps / movhps (`q`: the 64-bit half) between an XMM register and m64.
fn movlh_mem(i: &Instruction, q: u32) -> Option<String> {
    let mut o = Out::default();
    let body = if i.op_kind(0) == OpKind::Memory {
        let s = xmm(i, 1)?;
        format!("M64({}) = ctx->xmm[{s}].q[{q}];", o.ea(i)?)
    } else {
        let d = xmm(i, 0)?;
        if i.op_kind(1) != OpKind::Memory {
            return None;
        }
        format!("ctx->xmm[{d}].q[{q}] = M64({});", o.ea(i)?)
    };
    Some(o.finish(&body))
}

/// movlhps (d.q1 = s.q0) / movhlps (d.q0 = s.q1).
fn movlh_reg(i: &Instruction, dq: u32, sq: u32) -> Option<String> {
    let (d, s) = (xmm(i, 0)?, xmm(i, 1)?);
    Some(format!(
        "  ctx->xmm[{d}].q[{dq}] = ctx->xmm[{s}].q[{sq}];\n"
    ))
}

fn movmskps(i: &Instruction) -> Option<String> {
    let s = xmm(i, 1)?;
    let e = format!(
        "(ctx->xmm[{s}].u[0] >> 31) | (ctx->xmm[{s}].u[1] >> 31) << 1 | \
         (ctx->xmm[{s}].u[2] >> 31) << 2 | (ctx->xmm[{s}].u[3] >> 31) << 3"
    );
    if i.op_kind(0) != OpKind::Register {
        return None;
    }
    Some(format!("  {}\n", reg_write(i.op_register(0), &e)?))
}

/// andps / andnps / orps / xorps: `op` with `D` and `S` for the 64-bit
/// halves of the destination and source.
fn logic(i: &Instruction, op: &str) -> Option<String> {
    let d = xmm(i, 0)?;
    let mut o = Out::default();
    let s = src_x(i, 1, &mut o)?;
    let mut body = format!("uc2_xmm s = {s};\n");
    for q in 0..2 {
        let e = op
            .replace('D', &format!("ctx->xmm[{d}].q[{q}]"))
            .replace('S', &format!("s.q[{q}]"));
        let _ = writeln!(body, "ctx->xmm[{d}].q[{q}] = {e};");
    }
    Some(o.finish_block(&body))
}

/// Result lanes from the destination (`x`) and source (`y`) words.
fn permute(i: &Instruction, lanes: [(&str, u32); 4]) -> Option<String> {
    let d = xmm(i, 0)?;
    let mut o = Out::default();
    let s = src_x(i, 1, &mut o)?;
    let mut body = format!("uc2_xmm x = ctx->xmm[{d}], y = {s};\n");
    for (k, (from, l)) in lanes.iter().enumerate() {
        let _ = writeln!(body, "ctx->xmm[{d}].u[{k}] = {from}.u[{l}];");
    }
    Some(o.finish_block(&body))
}

fn shufps(i: &Instruction) -> Option<String> {
    let m = i.immediate8() as u32;
    permute(
        i,
        [
            ("x", m & 3),
            ("x", (m >> 2) & 3),
            ("y", (m >> 4) & 3),
            ("y", (m >> 6) & 3),
        ],
    )
}

/// cvtpi2ps xmm, mm/m64. Only the register form is an MMX instruction.
fn cvtpi2ps(i: &Instruction) -> Option<String> {
    let d = xmm(i, 0)?;
    let mut o = Out::default();
    let mut body = String::new();
    let v = match mm(i, 1) {
        Some(k) => {
            body += "uc2_mmx_enter(ctx);\n";
            format!("uc2_mm_get(ctx, {k})")
        }
        None if i.op_kind(1) == OpKind::Memory => format!("M64({})", o.ea(i)?),
        None => return None,
    };
    let _ = write!(
        body,
        "uc2_xmm_st(ctx, {d}, uc2_sse_cvtpi2ps(uc2_xmm_ld(ctx, {d}), {v}));"
    );
    Some(o.finish(&body))
}

/// cvtps2pi / cvttps2pi mm, xmm/m64.
fn cvtps2pi(i: &Instruction, insn: &str) -> Option<String> {
    let d = mm(i, 0)?;
    let mut o = Out::default();
    let s = src_ps(i, 1, W::Q64, &mut o)?;
    Some(o.finish(&format!(
        "uc2_mmx_enter(ctx);\nuc2_mm_set(ctx, {d}, uc2_sse_{insn}({s}));"
    )))
}

/// cvtss2si / cvttss2si r32, xmm/m32.
fn cvtss2si(i: &Instruction, insn: &str) -> Option<String> {
    if i.op_kind(0) != OpKind::Register {
        return None;
    }
    let r = i.op_register(0);
    if !r.is_gpr32() {
        return None;
    }
    let mut o = Out::default();
    let s = src_ps(i, 1, W::S32, &mut o)?;
    let e = format!("(uint32_t)uc2_sse_{insn}({s})");
    Some(o.finish(&reg_write(r, &e)?))
}

/// cvtsi2ss xmm, r/m32.
fn cvtsi2ss(i: &Instruction) -> Option<String> {
    let d = xmm(i, 0)?;
    let v = read(i, 1, 32)?;
    Some(format!(
        "  uc2_xmm_st(ctx, {d}, uc2_sse_cvtsi2ss(uc2_xmm_ld(ctx, {d}), (int32_t){v}));\n"
    ))
}

/// C statements for SSE1 instruction `i` (`live`: flags live after it), or
/// `None` for an unsupported form.
pub(super) fn lift(i: &Instruction, live: Flags) -> Option<String> {
    use Mnemonic as M;
    match i.mnemonic() {
        M::Movaps | M::Movntps => mov128(i, true),
        M::Movups => mov128(i, false),
        M::Movss => movss(i),
        M::Movlps => movlh_mem(i, 0),
        M::Movhps => movlh_mem(i, 1),
        M::Movlhps => movlh_reg(i, 1, 0),
        M::Movhlps => movlh_reg(i, 0, 1),
        M::Movmskps => movmskps(i),

        M::Addps => arith(i, "addps", W::P128),
        M::Addss => arith(i, "addss", W::S32),
        M::Subps => arith(i, "subps", W::P128),
        M::Subss => arith(i, "subss", W::S32),
        M::Mulps => arith(i, "mulps", W::P128),
        M::Mulss => arith(i, "mulss", W::S32),
        M::Divps => arith(i, "divps", W::P128),
        M::Divss => arith(i, "divss", W::S32),
        M::Sqrtps => arith(i, "sqrtps", W::P128),
        M::Sqrtss => arith(i, "sqrtss", W::S32),
        M::Rcpps => arith(i, "rcpps", W::P128),
        M::Rcpss => arith(i, "rcpss", W::S32),
        M::Rsqrtps => arith(i, "rsqrtps", W::P128),
        M::Rsqrtss => arith(i, "rsqrtss", W::S32),
        M::Maxps => arith(i, "maxps", W::P128),
        M::Maxss => arith(i, "maxss", W::S32),
        M::Minps => arith(i, "minps", W::P128),
        M::Minss => arith(i, "minss", W::S32),
        M::Cmpps => cmp(i, "cmpps", W::P128),
        M::Cmpss => cmp(i, "cmpss", W::S32),
        M::Comiss => comi(i, "comiss", live),
        M::Ucomiss => comi(i, "ucomiss", live),

        M::Andps => logic(i, "D & S"),
        M::Andnps => logic(i, "~D & S"),
        M::Orps => logic(i, "D | S"),
        M::Xorps => logic(i, "D ^ S"),
        M::Shufps => shufps(i),
        M::Unpcklps => permute(i, [("x", 0), ("y", 0), ("x", 1), ("y", 1)]),
        M::Unpckhps => permute(i, [("x", 2), ("y", 2), ("x", 3), ("y", 3)]),

        M::Cvtpi2ps => cvtpi2ps(i),
        M::Cvtps2pi => cvtps2pi(i, "cvtps2pi"),
        M::Cvttps2pi => cvtps2pi(i, "cvttps2pi"),
        M::Cvtss2si => cvtss2si(i, "cvtss2si"),
        M::Cvttss2si => cvtss2si(i, "cvttss2si"),
        M::Cvtsi2ss => cvtsi2ss(i),

        M::Ldmxcsr => Some(format!(
            "  uc2_sse_ldmxcsr(ctx, 0x{:08x}u, M32({}));\n",
            i.ip32(),
            ea(i)?
        )),
        M::Stmxcsr => Some(format!("  M32({}) = uc2_sse_stmxcsr();\n", ea(i)?)),
        // Hints and store ordering: nothing to do (a prefetch never faults).
        M::Prefetchnta | M::Prefetcht0 | M::Prefetcht1 | M::Prefetcht2 | M::Sfence => {
            Some(String::new())
        }
        _ => None,
    }
}
