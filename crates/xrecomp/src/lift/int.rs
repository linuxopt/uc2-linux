//! Integer instruction lifting: the mnemonic dispatcher and the C builder
//! shared by the family modules `int_alu` (arithmetic, logic, xadd,
//! cmpxchg), `int_shift` (shifts, rotates, shld/shrd), `int_muldiv`
//! (mul/imul/div/idiv and the sign extensions) and `int_misc` (moves, bit
//! instructions, setcc/cmovcc, stack and flag instructions).
//!
//! Every lifter returns `None` for a form it does not support, which the
//! caller lowers to `uc2_unimpl`. `lock`-prefixed instructions and `xchg`
//! with a memory operand go to the atomic lowering ([`super::atomic`]).

use super::flags::{self, Template};
use super::operand::is_mem;
use super::{atomic, int_alu as alu, int_misc as misc, int_muldiv as muldiv, int_shift as shift};
use crate::liveness::Flags;
use iced_x86::{Instruction, Mnemonic};

/// C statements for the integer instruction `i` with `live` the flags live
/// after it, or `None` if it is not a supported integer instruction form.
pub(super) fn lift(i: &Instruction, live: Flags) -> Option<String> {
    use Mnemonic as M;
    use alu::Alu;
    use flags::Shift;
    if i.has_lock_prefix() {
        return atomic::lift(i, live);
    }
    match i.mnemonic() {
        M::Add => alu::binary(i, live, Alu::Add),
        M::Adc => alu::binary(i, live, Alu::Adc),
        M::Sub => alu::binary(i, live, Alu::Sub),
        M::Sbb => alu::binary(i, live, Alu::Sbb),
        M::Cmp => alu::binary(i, live, Alu::Cmp),
        M::And => alu::binary(i, live, Alu::And),
        M::Or => alu::binary(i, live, Alu::Or),
        M::Xor => alu::binary(i, live, Alu::Xor),
        M::Test => alu::binary(i, live, Alu::Test),
        M::Inc | M::Dec | M::Neg | M::Not => alu::unary(i, live),
        M::Xadd => alu::xadd(i, live),
        M::Cmpxchg => alu::cmpxchg(i, live),
        M::Cmpxchg8b => alu::cmpxchg8b(i, live),

        M::Shl | M::Sal => shift::shift(i, live, Shift::Shl),
        M::Shr => shift::shift(i, live, Shift::Shr),
        M::Sar => shift::shift(i, live, Shift::Sar),
        M::Rol => shift::shift(i, live, Shift::Rol),
        M::Ror => shift::shift(i, live, Shift::Ror),
        M::Rcl => shift::shift(i, live, Shift::Rcl),
        M::Rcr => shift::shift(i, live, Shift::Rcr),
        M::Shld => shift::double(i, live, Shift::Shld),
        M::Shrd => shift::double(i, live, Shift::Shrd),

        M::Mul => muldiv::mul1(i, live, false),
        M::Imul if i.op_count() == 1 => muldiv::mul1(i, live, true),
        M::Imul => muldiv::imul_n(i, live),
        M::Div => muldiv::div(i, false),
        M::Idiv => muldiv::div(i, true),
        M::Cbw | M::Cwde | M::Cwd | M::Cdq => muldiv::extend(i),

        M::Mov => misc::mov(i),
        M::Movzx => misc::movx(i, false),
        M::Movsx => misc::movx(i, true),
        M::Lea => misc::lea(i),
        M::Xchg if is_mem(i, 0) || is_mem(i, 1) => atomic::xchg(i),
        M::Xchg => misc::xchg(i),
        M::Bswap => misc::bswap(i),
        m if is_setcc(m) => misc::setcc(i),
        m if is_cmovcc(m) => misc::cmovcc(i),
        M::Bt | M::Bts | M::Btr | M::Btc => misc::bt(i, live),
        M::Bsf | M::Bsr => misc::bsf(i, live),
        M::Push => misc::push(i),
        M::Pop => misc::pop(i),
        M::Pushad => misc::pushad(),
        M::Popad => misc::popad(),
        M::Pushfd => misc::pushfd(),
        M::Popfd => misc::popfd(i),
        M::Leave => misc::leave(i),
        M::Enter => misc::enter(i),
        M::Xlatb => misc::xlatb(i),
        M::Lahf => misc::lahf(),
        M::Sahf => misc::flag_op(live, &flags::sahf(), Some("uint32_t h = ctx->r[EAX] >> 8;")),
        M::Clc => misc::flag_op(live, &flags::one(Flags::CF, "0"), None),
        M::Stc => misc::flag_op(live, &flags::one(Flags::CF, "1"), None),
        M::Cmc => misc::flag_op(live, &flags::one(Flags::CF, "!ctx->cf"), None),
        M::Cld => misc::flag_op(live, &flags::one(Flags::DF, "0"), None),
        M::Std => misc::flag_op(live, &flags::one(Flags::DF, "1"), None),
        _ => None,
    }
}

fn is_setcc(m: Mnemonic) -> bool {
    use Mnemonic as M;
    matches!(
        m,
        M::Seto
            | M::Setno
            | M::Setb
            | M::Setae
            | M::Sete
            | M::Setne
            | M::Setbe
            | M::Seta
            | M::Sets
            | M::Setns
            | M::Setp
            | M::Setnp
            | M::Setl
            | M::Setge
            | M::Setle
            | M::Setg
    )
}

fn is_cmovcc(m: Mnemonic) -> bool {
    use Mnemonic as M;
    matches!(
        m,
        M::Cmovo
            | M::Cmovno
            | M::Cmovb
            | M::Cmovae
            | M::Cmove
            | M::Cmovne
            | M::Cmovbe
            | M::Cmova
            | M::Cmovs
            | M::Cmovns
            | M::Cmovp
            | M::Cmovnp
            | M::Cmovl
            | M::Cmovge
            | M::Cmovle
            | M::Cmovg
    )
}

/// The `intN_t` C type for a width.
pub(super) fn stype(bits: u32) -> &'static str {
    match bits {
        8 => "int8_t",
        16 => "int16_t",
        _ => "int32_t",
    }
}

/// `(T)(e)` for widths below 32 (where C arithmetic promotes to `int`).
pub(super) fn trunc(bits: u32, e: &str) -> String {
    if bits == 32 {
        e.to_string()
    } else {
        format!("({})({e})", super::operand::ctype(bits))
    }
}

/// Indented C statements for one instruction.
pub(super) struct C {
    s: String,
    depth: usize,
}

impl C {
    pub fn new() -> C {
        C {
            s: String::new(),
            depth: 1,
        }
    }

    pub fn line(&mut self, l: &str) {
        for _ in 0..self.depth {
            self.s.push_str("  ");
        }
        self.s.push_str(l);
        self.s.push('\n');
    }

    /// `head {` (or `{`), indenting what follows.
    pub fn open(&mut self, head: &str) {
        if head.is_empty() {
            self.line("{");
        } else {
            self.line(&format!("{head} {{"));
        }
        self.depth += 1;
    }

    pub fn close(&mut self) {
        self.depth -= 1;
        self.line("}");
    }

    /// `} tail` (e.g. the `while (…);` of a `do` block).
    pub fn close_with(&mut self, tail: &str) {
        self.depth -= 1;
        self.line(&format!("}} {tail}"));
    }

    /// Assignments of the live flags among `t`.
    pub fn flags(&mut self, live: Flags, t: &[Template]) {
        self.s += &flags::assign(live, t, &"  ".repeat(self.depth));
    }

    pub fn done(self) -> Option<String> {
        Some(self.s)
    }
}
