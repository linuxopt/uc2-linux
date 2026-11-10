//! x87 FPU lifting, onto the `guest.h` x87 helpers (`uc2_x87_*` on the
//! context, `uc2_fpu_*` host instructions on values).
//!
//! Arithmetic is C on `long double` (the host x87 80-bit format) with the
//! guest's control word loaded in the host FPU, so precision and rounding
//! control and the exception flags come from the host executing the same
//! operation: the register forms of `fadd fsub fsubr fmul fdiv fdivr` (and
//! `p`), the integer-operand forms (`fiadd` …, exact conversions), `fchs`,
//! `fabs`, the loads (`fld fild`, `fld1`, `fldz`) and the m32/m64 stores.
//! Everything else is a host instruction in inline asm: arithmetic and
//! `fcom` with an m32/m64 operand (run on the memory operand: a separate
//! conversion would raise DE / pick the NaN differently when ST(0) is a
//! NaN), `fsqrt frndint fscale fprem fprem1 fxtract fsin fcos fsincos fptan
//! fpatan fyl2x fyl2xp1 f2xm1`, `fist`/`fistp`, the register compares
//! (`fcom` / `fucom` decide which NaNs raise IE), `ftst`, `fxam` and the
//! irrational constants (rounded per RC).
//!
//! Register reads check the tag and handle stack underflow; pushes handle
//! overflow (masked SDM responses, see `guest.h`). `fisttp` (SSE3), `fbld`
//! and `fbstp` (not used by the game) are left to `uc2_unimpl`.

use super::flags::{self, Template};
use super::operand::{ea, reg_write};
use crate::liveness::Flags;
use iced_x86::{Instruction, MemorySize, Mnemonic, OpKind, Register};
use std::fmt::Write as _;

/// True for the instructions this module lowers.
pub(super) fn is_x87(i: &Instruction) -> bool {
    use Mnemonic as M;
    matches!(
        i.mnemonic(),
        M::Fld
            | M::Fild
            | M::Fst
            | M::Fstp
            | M::Fist
            | M::Fistp
            | M::Fxch
            | M::Fadd
            | M::Faddp
            | M::Fiadd
            | M::Fsub
            | M::Fsubp
            | M::Fisub
            | M::Fsubr
            | M::Fsubrp
            | M::Fisubr
            | M::Fmul
            | M::Fmulp
            | M::Fimul
            | M::Fdiv
            | M::Fdivp
            | M::Fidiv
            | M::Fdivr
            | M::Fdivrp
            | M::Fidivr
            | M::Fchs
            | M::Fabs
            | M::Fsqrt
            | M::Frndint
            | M::Fscale
            | M::Fprem
            | M::Fprem1
            | M::Fxtract
            | M::Fsin
            | M::Fcos
            | M::Fsincos
            | M::Fptan
            | M::Fpatan
            | M::Fyl2x
            | M::Fyl2xp1
            | M::F2xm1
            | M::Fcom
            | M::Fcomp
            | M::Fcompp
            | M::Fucom
            | M::Fucomp
            | M::Fucompp
            | M::Ficom
            | M::Ficomp
            | M::Fcomi
            | M::Fcomip
            | M::Fucomi
            | M::Fucomip
            | M::Ftst
            | M::Fxam
            | M::Fld1
            | M::Fldz
            | M::Fldpi
            | M::Fldl2e
            | M::Fldl2t
            | M::Fldlg2
            | M::Fldln2
            | M::Fnstsw
            | M::Fstsw
            | M::Fnstcw
            | M::Fstcw
            | M::Fldcw
            | M::Fnclex
            | M::Fclex
            | M::Fninit
            | M::Finit
            | M::Wait
            | M::Ffree
            | M::Fnstenv
            | M::Fstenv
            | M::Fldenv
            | M::Fnsave
            | M::Fsave
            | M::Frstor
    ) || fcmov_cond(i.mnemonic()).is_some()
}

/// The `ST(i)` index of operand `op`, if it is an x87 register.
fn st(i: &Instruction, op: u32) -> Option<u32> {
    if i.op_kind(op) != OpKind::Register {
        return None;
    }
    let k = (i.op_register(op) as u32).wrapping_sub(Register::ST0 as u32);
    (k < 8).then_some(k)
}

/// The memory operand's value as a `long double` C expression.
fn mem_value(i: &Instruction) -> Option<String> {
    let a = ea(i)?;
    Some(match i.memory_size() {
        MemorySize::Float32 => format!("(long double)MF32({a})"),
        MemorySize::Float64 => format!("(long double)MF64({a})"),
        MemorySize::Float80 => format!("uc2_ld80({a})"),
        MemorySize::Int16 => format!("(long double)(int16_t)M16({a})"),
        MemorySize::Int32 => format!("(long double)(int32_t)M32({a})"),
        MemorySize::Int64 => format!("(long double)(int64_t)M64({a})"),
        _ => return None,
    })
}

/// `m32`/`m64` for a floating-point memory operand of an arithmetic or
/// compare instruction.
fn fp_mem_suffix(i: &Instruction) -> Option<&'static str> {
    match i.memory_size() {
        MemorySize::Float32 => Some("m32"),
        MemorySize::Float64 => Some("m64"),
        _ => None,
    }
}

fn is_mem_operand(i: &Instruction) -> bool {
    i.op_count() == 1 && i.op_kind(0) == OpKind::Memory
}

#[derive(Clone, Copy)]
enum Arith {
    Add,
    Sub,
    Subr,
    Mul,
    Div,
    Divr,
}

impl Arith {
    fn name(self) -> &'static str {
        match self {
            Arith::Add => "fadd",
            Arith::Sub => "fsub",
            Arith::Subr => "fsubr",
            Arith::Mul => "fmul",
            Arith::Div => "fdiv",
            Arith::Divr => "fdivr",
        }
    }

    /// `d = <expr>` for destination value `d` and source value `s`.
    fn expr(self, d: &str, s: &str) -> String {
        match self {
            Arith::Add => format!("{d} + {s}"),
            Arith::Sub => format!("{d} - {s}"),
            Arith::Subr => format!("{s} - {d}"),
            Arith::Mul => format!("{d} * {s}"),
            Arith::Div => format!("{d} / {s}"),
            Arith::Divr => format!("{s} / {d}"),
        }
    }
}

fn reg(k: u32) -> String {
    format!("UC2_ST(ctx, {k})")
}

const POP: &str = "  uc2_x87_pop(ctx);\n";

/// `op m`, `op st(0), st(i)`, `op st(i), st(0)`, `opp st(i), st(0)`, `fiop m`.
fn arith(i: &Instruction, op: Arith, pop: bool) -> Option<String> {
    if is_mem_operand(i) {
        // m32/m64: the host instruction on the memory operand (see
        // `UC2_FPU_MEM_OP` in guest.h); integer operands convert exactly.
        let e = match fp_mem_suffix(i) {
            Some(sfx) => format!("uc2_fpu_{}_{sfx}({}, {})", op.name(), reg(0), ea(i)?),
            None => op.expr(&reg(0), &mem_value(i)?),
        };
        return Some(format!(
            "  if (uc2_x87_need(ctx, 0, 0, 0)) {} = {e};\n",
            reg(0)
        ));
    }
    let (d, s) = (st(i, 0)?, st(i, 1)?);
    let e = op.expr(&reg(d), &reg(s));
    let mut out = format!(
        "  if (uc2_x87_need(ctx, {d}, {d}, {s})) {} = {e};\n",
        reg(d)
    );
    if pop {
        out += POP;
    }
    Some(out)
}

/// ST(0) := f(ST(0)), with C1 cleared when `c1` (fchs, fabs).
fn unary(f: &str, c1: bool) -> String {
    let mut out = format!(
        "  if (uc2_x87_need(ctx, 0, 0, 0)) {} = {};\n",
        reg(0),
        f.replace('X', &reg(0))
    );
    if c1 {
        out += "  uc2_x87_set_c1(ctx, 0);\n";
    }
    out
}

/// ST(1) := f(ST(0), ST(1)), pop (fpatan, fyl2x, fyl2xp1).
fn binary_pop(f: &str) -> String {
    format!(
        "  if (uc2_x87_need(ctx, 1, 0, 1)) {} = {f}({}, {});\n{POP}",
        reg(1),
        reg(0),
        reg(1)
    )
}

fn push(value: &str) -> String {
    format!("  if (uc2_x87_push(ctx)) {} = {value};\n", reg(0))
}

fn load(i: &Instruction) -> Option<String> {
    if let Some(k) = st(i, 0) {
        // The source is read before the push.
        return Some(format!(
            "  {{\n    long double v = uc2_x87_get(ctx, {k});\n  {}  }}\n",
            push("v")
        ));
    }
    Some(push(&mem_value(i)?))
}

fn store(i: &Instruction, pop: bool) -> Option<String> {
    let v = "uc2_x87_get(ctx, 0)";
    let mut out = if let Some(k) = st(i, 0) {
        format!("  uc2_x87_put(ctx, {k}, {v});\n")
    } else {
        let a = ea(i)?;
        match i.memory_size() {
            MemorySize::Float32 => format!("  MF32({a}) = (float){v};\n"),
            MemorySize::Float64 => format!("  MF64({a}) = (double){v};\n"),
            MemorySize::Float80 => format!("  uc2_st80({a}, {v});\n"),
            _ => return None,
        }
    };
    if pop {
        out += POP;
    }
    Some(out)
}

fn store_int(i: &Instruction, pop: bool) -> Option<String> {
    let a = ea(i)?;
    let v = "uc2_x87_get(ctx, 0)";
    let mut out = match i.memory_size() {
        MemorySize::Int16 => format!("  M16({a}) = (uint16_t)uc2_fpu_fist16({v});\n"),
        MemorySize::Int32 => format!("  M32({a}) = (uint32_t)uc2_fpu_fist32({v});\n"),
        MemorySize::Int64 if pop => format!("  M64({a}) = (uint64_t)uc2_fpu_fist64({v});\n"),
        _ => return None,
    };
    if pop {
        out += POP;
    }
    Some(out)
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum CmpKind {
    /// fcom family: IE on any NaN; result in C0 C2 C3.
    Fcom,
    /// fucom family: IE only on an SNaN.
    Fucom,
}

/// Compares (`pops` pops after). `eflags`: fcomi/fucomi set ZF PF CF and
/// clear OF SF AF instead of C0 C2 C3 (C1 is cleared either way).
fn compare(i: &Instruction, kind: CmpKind, pops: u32, eflags: bool, live: Flags) -> Option<String> {
    let f = match kind {
        CmpKind::Fcom => "uc2_fpu_fcom",
        CmpKind::Fucom => "uc2_fpu_fucom",
    };
    let (check, call) = match i.mnemonic() {
        Mnemonic::Ftst => ("0, 0".to_string(), format!("uc2_fpu_ftst({})", reg(0))),
        Mnemonic::Fcompp | Mnemonic::Fucompp => {
            ("0, 1".to_string(), format!("{f}({}, {})", reg(0), reg(1)))
        }
        _ if is_mem_operand(i) => {
            let call = match fp_mem_suffix(i) {
                Some(sfx) => format!("uc2_fpu_fcom_{sfx}({}, {})", reg(0), ea(i)?),
                None => format!("{f}({}, {})", reg(0), mem_value(i)?),
            };
            ("0, 0".to_string(), call)
        }
        _ => {
            let k = st(i, 1)?;
            (format!("0, {k}"), format!("{f}({}, {})", reg(0), reg(k)))
        }
    };
    let mut out = String::from("  {\n    uint32_t w = UC2_X87_UNORDERED;\n");
    let _ = writeln!(out, "    if (uc2_x87_have(ctx, {check})) w = {call};");
    if eflags {
        let t: Vec<Template> = vec![
            (Flags::CF, "(w >> 8) & 1".into()),
            (Flags::PF, "(w >> 10) & 1".into()),
            (Flags::ZF, "(w >> 14) & 1".into()),
            (Flags::OF, "0".into()),
            (Flags::SF, "0".into()),
            (Flags::AF, "0".into()),
        ];
        out += "    uc2_x87_set_c1(ctx, 0);\n";
        out += &flags::assign(live, &t, "    ");
        if !flags::uses(live, &t, "w") {
            out += "    (void)w;\n";
        }
    } else {
        out += "    uc2_x87_set_cc(ctx, w);\n";
    }
    for _ in 0..pops {
        out += "  ";
        out += POP;
    }
    out += "  }\n";
    Some(out)
}

/// The C condition (on the context's flag fields) of an `fcmovcc`.
fn fcmov_cond(m: Mnemonic) -> Option<&'static str> {
    use Mnemonic as M;
    Some(match m {
        M::Fcmovb => "ctx->cf",
        M::Fcmove => "ctx->zf",
        M::Fcmovbe => "(ctx->cf | ctx->zf)",
        M::Fcmovu => "ctx->pf",
        M::Fcmovnb => "!ctx->cf",
        M::Fcmovne => "!ctx->zf",
        M::Fcmovnbe => "!(ctx->cf | ctx->zf)",
        M::Fcmovnu => "!ctx->pf",
        _ => return None,
    })
}

/// `fnstsw ax` / `fnstsw m16`.
fn fnstsw(i: &Instruction) -> Option<String> {
    match i.op_kind(0) {
        OpKind::Register if i.op_register(0) == Register::AX => Some(format!(
            "  {}\n",
            reg_write(Register::AX, "uc2_x87_fsw(ctx)")?
        )),
        OpKind::Memory => Some(format!("  M16({}) = uc2_x87_fsw(ctx);\n", ea(i)?)),
        _ => None,
    }
}

/// C statements for x87 instruction `i` (`live`: flags live after it), or
/// `None` for an unsupported form.
pub(super) fn lift(i: &Instruction, live: Flags) -> Option<String> {
    use Mnemonic as M;
    let m = i.mnemonic();
    if let Some(cond) = fcmov_cond(m) {
        let k = st(i, 1)?;
        return Some(format!(
            "  if (uc2_x87_need(ctx, 0, 0, {k}) && {cond}) {} = {};\n",
            reg(0),
            reg(k)
        ));
    }
    let ctx_call = |f: &str| Some(format!("  uc2_x87_{f}(ctx);\n"));
    let ctx_ea_call = |f: &str| Some(format!("  uc2_x87_{f}(ctx, {});\n", ea(i)?));
    match m {
        M::Fld | M::Fild => load(i),
        M::Fst => store(i, false),
        M::Fstp => store(i, true),
        M::Fist => store_int(i, false),
        M::Fistp => store_int(i, true),
        M::Fxch => Some(format!("  uc2_x87_fxch(ctx, {});\n", st(i, 1)?)),
        M::Ffree => Some(format!("  uc2_x87_ffree(ctx, {});\n", st(i, 0)?)),

        M::Fadd | M::Fiadd => arith(i, Arith::Add, false),
        M::Faddp => arith(i, Arith::Add, true),
        M::Fsub | M::Fisub => arith(i, Arith::Sub, false),
        M::Fsubp => arith(i, Arith::Sub, true),
        M::Fsubr | M::Fisubr => arith(i, Arith::Subr, false),
        M::Fsubrp => arith(i, Arith::Subr, true),
        M::Fmul | M::Fimul => arith(i, Arith::Mul, false),
        M::Fmulp => arith(i, Arith::Mul, true),
        M::Fdiv | M::Fidiv => arith(i, Arith::Div, false),
        M::Fdivp => arith(i, Arith::Div, true),
        M::Fdivr | M::Fidivr => arith(i, Arith::Divr, false),
        M::Fdivrp => arith(i, Arith::Divr, true),

        M::Fchs => Some(unary("-X", true)),
        M::Fabs => Some(unary("__builtin_fabsl(X)", true)),
        M::Fsqrt => Some(unary("uc2_fpu_fsqrt(X)", false)),
        M::Frndint => Some(unary("uc2_fpu_frndint(X)", false)),
        M::F2xm1 => Some(unary("uc2_fpu_f2xm1(X)", false)),
        M::Fscale => Some(format!(
            "  if (uc2_x87_need(ctx, 0, 0, 1)) {} = uc2_fpu_fscale({}, {});\n",
            reg(0),
            reg(0),
            reg(1)
        )),
        M::Fpatan => Some(binary_pop("uc2_fpu_fpatan")),
        M::Fyl2x => Some(binary_pop("uc2_fpu_fyl2x")),
        M::Fyl2xp1 => Some(binary_pop("uc2_fpu_fyl2xp1")),
        M::Fprem => ctx_call("fprem"),
        M::Fprem1 => ctx_call("fprem1"),
        M::Fxtract => ctx_call("fxtract"),
        M::Fsin => ctx_call("fsin"),
        M::Fcos => ctx_call("fcos"),
        M::Fsincos => ctx_call("fsincos"),
        M::Fptan => ctx_call("fptan"),
        M::Fxam => ctx_call("fxam"),

        M::Fcom | M::Ficom | M::Ftst => compare(i, CmpKind::Fcom, 0, false, live),
        M::Fcomp | M::Ficomp => compare(i, CmpKind::Fcom, 1, false, live),
        M::Fcompp => compare(i, CmpKind::Fcom, 2, false, live),
        M::Fucom => compare(i, CmpKind::Fucom, 0, false, live),
        M::Fucomp => compare(i, CmpKind::Fucom, 1, false, live),
        M::Fucompp => compare(i, CmpKind::Fucom, 2, false, live),
        M::Fcomi => compare(i, CmpKind::Fcom, 0, true, live),
        M::Fcomip => compare(i, CmpKind::Fcom, 1, true, live),
        M::Fucomi => compare(i, CmpKind::Fucom, 0, true, live),
        M::Fucomip => compare(i, CmpKind::Fucom, 1, true, live),

        M::Fld1 => Some(push("1.0L")),
        M::Fldz => Some(push("0.0L")),
        M::Fldpi => Some(push("uc2_fpu_fldpi()")),
        M::Fldl2e => Some(push("uc2_fpu_fldl2e()")),
        M::Fldl2t => Some(push("uc2_fpu_fldl2t()")),
        M::Fldlg2 => Some(push("uc2_fpu_fldlg2()")),
        M::Fldln2 => Some(push("uc2_fpu_fldln2()")),

        M::Fnstsw | M::Fstsw => fnstsw(i),
        M::Fnstcw | M::Fstcw => Some(format!("  M16({}) = ctx->fcw;\n", ea(i)?)),
        M::Fldcw => Some(format!("  uc2_x87_fldcw(ctx, M16({}));\n", ea(i)?)),
        M::Fnclex | M::Fclex => ctx_call("fnclex"),
        M::Fninit | M::Finit => ctx_call("fninit"),
        // Exceptions are masked: nothing is pending.
        M::Wait => Some(String::new()),
        M::Fnstenv | M::Fstenv => ctx_ea_call("fnstenv"),
        M::Fldenv => ctx_ea_call("fldenv"),
        M::Fnsave | M::Fsave => ctx_ea_call("fnsave"),
        M::Frstor => ctx_ea_call("frstor"),
        _ => None,
    }
}
