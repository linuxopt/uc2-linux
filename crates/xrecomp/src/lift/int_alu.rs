//! add adc sub sbb cmp and or xor test, inc dec neg not, xadd, cmpxchg,
//! cmpxchg8b.

use super::flags;
use super::int::{C, trunc};
use super::operand::{bits, ctype, ea, is_mem, read, reg_read, reg_write, write};
use crate::liveness::Flags;
use iced_x86::{Instruction, Mnemonic, Register};

#[derive(Clone, Copy, PartialEq, Eq)]
pub(super) enum Alu {
    Add,
    Adc,
    Sub,
    Sbb,
    Cmp,
    And,
    Or,
    Xor,
    Test,
}

/// Two-operand arithmetic and logic: `op0 = op0 OP op1` (cmp/test only set
/// flags).
pub(super) fn binary(i: &Instruction, live: Flags, op: Alu) -> Option<String> {
    use Alu::*;
    let w = bits(i, 0)?;
    let (a, b) = (read(i, 0, w)?, read(i, 1, w)?);
    let (e, t) = match op {
        Add => ("a + b", flags::add(w)),
        Adc => ("a + b + c", flags::adc(w)),
        Sub | Cmp => ("a - b", flags::sub(w)),
        Sbb => ("a - b - c", flags::sbb(w)),
        And | Test => ("a & b", flags::logic(w)),
        Or => ("a | b", flags::logic(w)),
        Xor => ("a ^ b", flags::logic(w)),
    };
    let writes = !matches!(op, Cmp | Test);
    if !writes && !flags::any_live(live, &t) {
        return Some(String::new());
    }
    let carry = if matches!(op, Adc | Sbb) {
        ", c = ctx->cf"
    } else {
        ""
    };
    let mut c = C::new();
    c.open("");
    c.line(&format!(
        "{} a = {a}, b = {b}{carry}, r = {};",
        ctype(w),
        trunc(w, e)
    ));
    if writes {
        c.line(&write(i, 0, w, "r")?);
    } else if !flags::uses(live, &t, "r") {
        // cmp/test whose live flags do not need the result (e.g. only CF).
        c.line("(void)r;");
    }
    c.flags(live, &t);
    c.close();
    c.done()
}

/// inc dec neg not.
pub(super) fn unary(i: &Instruction, live: Flags) -> Option<String> {
    let w = bits(i, 0)?;
    let a = read(i, 0, w)?;
    let (e, t) = match i.mnemonic() {
        Mnemonic::Inc => ("a + 1", flags::inc(w)),
        Mnemonic::Dec => ("a - 1", flags::dec(w)),
        Mnemonic::Neg => ("0u - a", flags::neg(w)),
        _ => ("~a", Vec::new()),
    };
    let mut c = C::new();
    c.open("");
    c.line(&format!("{} a = {a}, r = {};", ctype(w), trunc(w, e)));
    c.line(&write(i, 0, w, "r")?);
    c.flags(live, &t);
    c.close();
    c.done()
}

/// `xadd dst, src`: `src = dst; dst = dst + src`, flags as add. A memory
/// destination is written first (its address may use the source register);
/// otherwise the destination is written last (`xadd eax, eax` keeps the sum).
pub(super) fn xadd(i: &Instruction, live: Flags) -> Option<String> {
    let w = bits(i, 0)?;
    let (a, b) = (read(i, 0, w)?, read(i, 1, w)?);
    let (wd, ws) = (write(i, 0, w, "r")?, write(i, 1, w, "a")?);
    let mut c = C::new();
    c.open("");
    c.line(&format!(
        "{} a = {a}, b = {b}, r = {};",
        ctype(w),
        trunc(w, "a + b")
    ));
    if is_mem(i, 0) {
        c.line(&wd);
        c.line(&ws);
    } else {
        c.line(&ws);
        c.line(&wd);
    }
    c.flags(live, &flags::add(w));
    c.close();
    c.done()
}

/// `cmpxchg dst, src`: compare the accumulator with `dst` (flags as cmp);
/// equal: `dst = src`; else the accumulator is loaded from `dst`, and a
/// memory `dst` is written back with its own value (as the CPU does).
pub(super) fn cmpxchg(i: &Instruction, live: Flags) -> Option<String> {
    let w = bits(i, 0)?;
    let acc = match w {
        8 => Register::AL,
        16 => Register::AX,
        _ => Register::EAX,
    };
    let (a, b, src) = (reg_read(acc)?, read(i, 0, w)?, read(i, 1, w)?);
    let t = flags::sub(w);
    let r = if flags::uses(live, &t, "r") {
        format!(", r = {}", trunc(w, "a - b"))
    } else {
        String::new()
    };
    let mut c = C::new();
    c.open("");
    c.line(&format!("{} a = {a}, b = {b}{r};", ctype(w)));
    c.flags(live, &t);
    c.open("if (a == b)");
    c.line(&write(i, 0, w, &src)?);
    c.close();
    c.open("else");
    if is_mem(i, 0) {
        c.line(&write(i, 0, w, "b")?);
    }
    c.line(&reg_write(acc, "b")?);
    c.close();
    c.close();
    c.done()
}

/// `cmpxchg8b m64`: compare EDX:EAX with `m64`; equal: `m64 = ECX:EBX`;
/// else EDX:EAX = `m64` (written back with its own value). Only ZF.
pub(super) fn cmpxchg8b(i: &Instruction, live: Flags) -> Option<String> {
    let addr = ea(i)?;
    let mut c = C::new();
    c.open("");
    c.line(&format!("uint32_t ad = {addr};"));
    c.line("uint64_t m = M64(ad);");
    c.line("uint8_t eq = m == (((uint64_t)ctx->r[EDX] << 32) | ctx->r[EAX]);");
    c.open("if (eq)");
    c.line("M64(ad) = ((uint64_t)ctx->r[ECX] << 32) | ctx->r[EBX];");
    c.close();
    c.open("else");
    c.line("M64(ad) = m;");
    c.line("ctx->r[EAX] = (uint32_t)m;");
    c.line("ctx->r[EDX] = (uint32_t)(m >> 32);");
    c.close();
    c.flags(live, &flags::zf_only("eq"));
    c.close();
    c.done()
}
