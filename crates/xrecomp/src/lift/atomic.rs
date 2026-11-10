//! `lock`-prefixed read-modify-write instructions and `xchg` with memory
//! (implicitly locked) as sequentially consistent `__atomic_*` builtins on
//! `MA8/MA16/MA32/MA64(ad)` (guest.h), `ad` being the memory operand's
//! address computed once, before any register is written.
//!
//! Flags are those of the plain instruction (the same templates), computed
//! from the old value the atomic operation returns: `a` (old memory value or
//! accumulator), `b` (source), `c` (carry in), `r` (result).
//!
//! * add sub and or xor inc dec, xadd: `__atomic_fetch_<op>`.
//! * not: `__atomic_fetch_xor` with all ones; bts btr btc:
//!   `__atomic_fetch_or/and/xor` with the bit mask.
//! * adc sbb neg: a `__atomic_compare_exchange_n` loop.
//! * cmpxchg, cmpxchg8b: `__atomic_compare_exchange_n` (on failure the
//!   accumulator gets the current value; memory is not written, which the
//!   plain instruction's write-back of the same value cannot be told from).
//! * xchg: `__atomic_exchange_n`.
//!
//! A `lock` prefix on any other instruction or on a register destination
//! is #UD on the CPU and returns `None` (unimplemented).

use super::flags::{self, Template};
use super::int::{C, stype, trunc};
use super::operand::{bits, ctype, ea, is_mem, read, reg_read, reg_write};
use crate::liveness::Flags;
use iced_x86::{Instruction, Mnemonic, OpKind, Register};

const SEQ: &str = "__ATOMIC_SEQ_CST";

/// C statements for the `lock`-prefixed instruction `i`.
pub(super) fn lift(i: &Instruction, live: Flags) -> Option<String> {
    use Mnemonic as M;
    if !is_mem(i, 0) {
        return None;
    }
    match i.mnemonic() {
        M::Add | M::Sub | M::And | M::Or | M::Xor => fetch_op(i, live),
        M::Adc | M::Sbb => carry_op(i, live),
        M::Inc | M::Dec | M::Neg | M::Not => unary(i, live),
        M::Xadd => xadd(i, live),
        M::Xchg => xchg(i),
        M::Cmpxchg => cmpxchg(i, live),
        M::Cmpxchg8b => cmpxchg8b(i, live),
        M::Bts | M::Btr | M::Btc => bit(i, live),
        _ => None,
    }
}

/// `{ uint32_t ad = <ea>;` for the memory operand.
fn open(i: &Instruction) -> Option<C> {
    let mut c = C::new();
    c.open("");
    c.line(&format!("uint32_t ad = {};", ea(i)?));
    Some(c)
}

/// `r = <e>` (when a live flag needs it), the live flags, and `(void)a`
/// when nothing reads the old value.
fn finish(mut c: C, live: Flags, w: u32, t: &[Template], e: &str, a_used: bool) -> Option<String> {
    let r = flags::uses(live, t, "r");
    if r {
        c.line(&format!("{} r = {};", ctype(w), trunc(w, e)));
    }
    if !r && !a_used && !flags::uses(live, t, "a") {
        c.line("(void)a;");
    }
    c.flags(live, t);
    c.close();
    c.done()
}

/// add sub and or xor with a register or immediate source.
fn fetch_op(i: &Instruction, live: Flags) -> Option<String> {
    let w = bits(i, 0)?;
    let b = read(i, 1, w)?;
    let (f, e, t) = match i.mnemonic() {
        Mnemonic::Add => ("add", "a + b", flags::add(w)),
        Mnemonic::Sub => ("sub", "a - b", flags::sub(w)),
        Mnemonic::And => ("and", "a & b", flags::logic(w)),
        Mnemonic::Or => ("or", "a | b", flags::logic(w)),
        _ => ("xor", "a ^ b", flags::logic(w)),
    };
    let mut c = open(i)?;
    c.line(&format!(
        "{} b = {b}, a = __atomic_fetch_{f}(MA{w}(ad), b, {SEQ});",
        ctype(w)
    ));
    finish(c, live, w, &t, e, false)
}

/// `do r = f(a); while (!CAS(&a, r));` with `a` the old value.
fn cas_loop(c: &mut C, w: u32, e: &str) {
    c.open("do");
    c.line(&format!("r = {};", trunc(w, e)));
    c.close_with(&format!(
        "while (!__atomic_compare_exchange_n(MA{w}(ad), &a, r, 0, {SEQ}, {SEQ}));"
    ));
}

/// adc sbb.
fn carry_op(i: &Instruction, live: Flags) -> Option<String> {
    let w = bits(i, 0)?;
    let b = read(i, 1, w)?;
    let (e, t) = match i.mnemonic() {
        Mnemonic::Adc => ("a + b + c", flags::adc(w)),
        _ => ("a - b - c", flags::sbb(w)),
    };
    let mut c = open(i)?;
    c.line(&format!(
        "{} b = {b}, c = ctx->cf, a = __atomic_load_n(MA{w}(ad), {SEQ}), r;",
        ctype(w)
    ));
    cas_loop(&mut c, w, e);
    c.flags(live, &t);
    c.close();
    c.done()
}

/// inc dec neg not.
fn unary(i: &Instruction, live: Flags) -> Option<String> {
    let w = bits(i, 0)?;
    let ty = ctype(w);
    let mut c = open(i)?;
    match i.mnemonic() {
        Mnemonic::Inc | Mnemonic::Dec => {
            let (f, e, t) = match i.mnemonic() {
                Mnemonic::Inc => ("add", "a + 1", flags::inc(w)),
                _ => ("sub", "a - 1", flags::dec(w)),
            };
            c.line(&format!(
                "{ty} a = __atomic_fetch_{f}(MA{w}(ad), ({ty})1, {SEQ});"
            ));
            finish(c, live, w, &t, e, false)
        }
        Mnemonic::Neg => {
            c.line(&format!("{ty} a = __atomic_load_n(MA{w}(ad), {SEQ}), r;"));
            cas_loop(&mut c, w, "0u - a");
            c.flags(live, &flags::neg(w));
            c.close();
            c.done()
        }
        _ => {
            let ones = if w == 32 { u32::MAX } else { (1u32 << w) - 1 };
            c.line(&format!(
                "__atomic_fetch_xor(MA{w}(ad), ({ty}){ones:#x}u, {SEQ});"
            ));
            c.close();
            c.done()
        }
    }
}

/// `xadd [m], reg`: the register gets the old value, memory the sum.
fn xadd(i: &Instruction, live: Flags) -> Option<String> {
    let w = bits(i, 0)?;
    let b = read(i, 1, w)?;
    let mut c = open(i)?;
    c.line(&format!(
        "{} b = {b}, a = __atomic_fetch_add(MA{w}(ad), b, {SEQ});",
        ctype(w)
    ));
    c.line(&reg_write(i.op_register(1), "a")?);
    finish(c, live, w, &flags::add(w), "a + b", true)
}

/// `xchg [m], reg` (either operand order; implicitly locked).
pub(super) fn xchg(i: &Instruction) -> Option<String> {
    let (m, r) = match (i.op_kind(0), i.op_kind(1)) {
        (OpKind::Memory, OpKind::Register) => (0, 1),
        (OpKind::Register, OpKind::Memory) => (1, 0),
        _ => return None,
    };
    let w = bits(i, m)?;
    let reg = i.op_register(r);
    let mut c = open(i)?;
    c.line(&format!(
        "{} b = {}, a = __atomic_exchange_n(MA{w}(ad), b, {SEQ});",
        ctype(w),
        read(i, r, w)?
    ));
    c.line(&reg_write(reg, "a")?);
    c.close();
    c.done()
}

/// `cmpxchg [m], reg`: flags of `acc - old`; on failure acc = old.
fn cmpxchg(i: &Instruction, live: Flags) -> Option<String> {
    let w = bits(i, 0)?;
    let acc = match w {
        8 => Register::AL,
        16 => Register::AX,
        _ => Register::EAX,
    };
    let src = read(i, 1, w)?;
    let mut c = open(i)?;
    // b starts as the expected value and ends as the old memory value.
    c.line(&format!("{} a = {}, b = a;", ctype(w), reg_read(acc)?));
    c.open(&format!(
        "if (!__atomic_compare_exchange_n(MA{w}(ad), &b, {src}, 0, {SEQ}, {SEQ}))"
    ));
    c.line(&reg_write(acc, "b")?);
    c.close();
    finish(c, live, w, &flags::sub(w), "a - b", true)
}

/// `cmpxchg8b [m]`: EDX:EAX against the qword; ECX:EBX on success, else
/// EDX:EAX = the qword. Only ZF.
fn cmpxchg8b(i: &Instruction, live: Flags) -> Option<String> {
    let mut c = open(i)?;
    c.line("uint64_t m = ((uint64_t)ctx->r[EDX] << 32) | ctx->r[EAX];");
    c.line(&format!(
        "uint8_t eq = __atomic_compare_exchange_n(MA64(ad), &m, \
         ((uint64_t)ctx->r[ECX] << 32) | ctx->r[EBX], 0, {SEQ}, {SEQ});"
    ));
    c.open("if (!eq)");
    c.line("ctx->r[EAX] = (uint32_t)m;");
    c.line("ctx->r[EDX] = (uint32_t)(m >> 32);");
    c.close();
    c.flags(live, &flags::zf_only("eq"));
    c.close();
    c.done()
}

/// `bts`/`btr`/`btc [m], reg/imm8` (16/32-bit), addressing as the plain
/// form (`int_misc::bt`): a register offset is signed and selects the
/// word/dword at `ea + (offset >> log2(width)) * width/8`.
fn bit(i: &Instruction, live: Flags) -> Option<String> {
    let w = bits(i, 0)?;
    if w == 8 {
        return None;
    }
    let ty = ctype(w);
    let mut c = C::new();
    c.open("");
    let k = match i.op_kind(1) {
        OpKind::Register => {
            let shift = if w == 32 { 5 } else { 4 };
            c.line(&format!("{ty} o = {};", read(i, 1, w)?));
            c.line(&format!(
                "uint32_t ad = (uint32_t)({} + (uint32_t)(({})o >> {shift}) * {}u);",
                ea(i)?,
                stype(w),
                w / 8
            ));
            format!("o & {}u", w - 1)
        }
        OpKind::Immediate8 => {
            c.line(&format!("uint32_t ad = {};", ea(i)?));
            format!("{}u", i.immediate8() as u32 & (w - 1))
        }
        _ => return None,
    };
    c.line(&format!("unsigned k = {k};"));
    let (f, mask) = match i.mnemonic() {
        Mnemonic::Bts => ("or", format!("({ty})(1u << k)")),
        Mnemonic::Btr => ("and", format!("({ty})~(1u << k)")),
        _ => ("xor", format!("({ty})(1u << k)")),
    };
    c.line(&format!(
        "{ty} v = __atomic_fetch_{f}(MA{w}(ad), {mask}, {SEQ});"
    ));
    let t = flags::bt();
    if !flags::any_live(live, &t) {
        c.line("(void)v;");
    }
    c.flags(live, &t);
    c.close();
    c.done()
}
