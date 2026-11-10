//! shl/sal shr sar rol ror rcl rcr shld shrd.
//!
//! The count is masked to 5 bits. A count of 0 leaves the destination and
//! every flag unchanged, so an immediate count of 0 emits nothing and a
//! `cl` count wraps the result write and flag updates in `if (n)` (liveness
//! treats these as may-defs, R19). 8/16-bit rotates rotate by the count
//! modulo the width (rcl/rcr: width + 1) but still update CF (and OF) for
//! any non-zero masked count, as the CPU does.

use super::flags::{self, Shift};
use super::int::{C, stype, trunc};
use super::operand::{bits, ctype, read, write};
use crate::liveness::Flags;
use iced_x86::{Instruction, OpKind, Register};

/// A shift count: the masked count as a C expression.
struct Count {
    expr: String,
    /// `cl`: unknown at lift time (the update is guarded by `if (n)`).
    runtime: bool,
    /// The immediate count, if known.
    imm: Option<u32>,
}

/// The count operand `op` (`None` if it is neither an immediate nor `cl`);
/// `Some(None)` for an immediate count of 0 (a no-op).
fn count(i: &Instruction, op: u32) -> Option<Option<Count>> {
    match i.op_kind(op) {
        OpKind::Immediate8 => {
            let n = i.immediate8() as u32 & 31;
            Some((n != 0).then(|| Count {
                expr: format!("{n}u"),
                runtime: false,
                imm: Some(n),
            }))
        }
        OpKind::Register if i.op_register(op) == Register::CL => Some(Some(Count {
            expr: "(uint8_t)ctx->r[ECX] & 31u".into(),
            runtime: true,
            imm: None,
        })),
        _ => None,
    }
}

/// One-operand shifts and rotates by an immediate or `cl`.
pub(super) fn shift(i: &Instruction, live: Flags, kind: Shift) -> Option<String> {
    let w = bits(i, 0)?;
    let t = ctype(w);
    let a = read(i, 0, w)?;
    let Some(Count {
        expr: n,
        runtime,
        imm,
    }) = count(i, 1)?
    else {
        return Some(String::new());
    };
    // OF is defined for a count of 1. An 8/16-bit rcl/rcr count of 1 mod
    // width + 1 rotates by 1 (iced reports OF written); the host CPU (AMD
    // Zen 4) also sets OF by the same formula for 0 mod width + 1 (a
    // rotation by 0; iced reports no flag change there). For 32-bit,
    // n % 33 == n.
    let rc = matches!(kind, Shift::Rcl | Shift::Rcr);
    let one = match imm {
        None => true,
        Some(n) => n == 1 || (rc && n % (w + 1) <= 1),
    };
    let wr = write(i, 0, w, "r")?;
    let mut c = C::new();
    c.open("");
    c.line(&format!("{t} a = {a};"));
    c.line(&format!("unsigned n = {n};"));
    if runtime {
        c.open("if (n)");
    }
    match kind {
        Shift::Shl => c.line(&format!("{t} r = {};", trunc(w, "(uint32_t)a << n"))),
        Shift::Shr => c.line(&format!("{t} r = {};", trunc(w, "a >> n"))),
        Shift::Sar => c.line(&format!("{t} r = ({t})(({})a >> n);", stype(w))),
        Shift::Rol | Shift::Ror => {
            c.line(&format!("unsigned m = n & {}u;", w - 1));
            let e = if kind == Shift::Rol {
                format!("(a << m) | (a >> (({w}u - m) & {}u))", w - 1)
            } else {
                format!("(a >> m) | (a << (({w}u - m) & {}u))", w - 1)
            };
            c.line(&format!("{t} r = {};", trunc(w, &e)));
        }
        Shift::Rcl | Shift::Rcr => {
            // The (w+1)-bit value CF:a, rotated by n mod (w+1).
            c.line(&format!("unsigned m = n % {}u;", w + 1));
            c.line(&format!("uint64_t x = ((uint64_t)ctx->cf << {w}) | a;"));
            let e = if kind == Shift::Rcl {
                format!("(x << m) | (x >> ({}u - m))", w + 1)
            } else {
                format!("(x >> m) | (x << ({}u - m))", w + 1)
            };
            c.line(&format!(
                "uint64_t y = ({e}) & {:#x}ull;",
                (1u64 << (w + 1)) - 1
            ));
            c.line(&format!("{t} r = ({t})y;"));
        }
        Shift::Shld | Shift::Shrd => return None,
    }
    c.line(&wr);
    c.flags(live, &flags::shift(kind, w, one));
    if runtime {
        c.close();
    }
    c.close();
    c.done()
}

/// `shld`/`shrd dst, src, count` (16/32-bit). The result and flags for a
/// 16-bit count above 16 are undefined on paper; the lifting follows the
/// host CPU (AMD Zen 4): shld shifts the 48-bit `dst:src:src` left, shrd
/// shifts `src:src:dst` right (the source repeats into the vacated bits),
/// and CF is 0. (Intel, per QEMU, shifts `dst:src:dst` for both.)
pub(super) fn double(i: &Instruction, live: Flags, kind: Shift) -> Option<String> {
    let w = bits(i, 0)?;
    if w == 8 {
        return None;
    }
    let t = ctype(w);
    let (a, b) = (read(i, 0, w)?, read(i, 1, w)?);
    let Some(Count {
        expr: n,
        runtime,
        imm,
    }) = count(i, 2)?
    else {
        return Some(String::new());
    };
    let one = imm.is_none_or(|n| n == 1);
    let wr = write(i, 0, w, "r")?;
    let mut c = C::new();
    c.open("");
    c.line(&format!("{t} a = {a}, b = {b};"));
    c.line(&format!("unsigned n = {n};"));
    if runtime {
        c.open("if (n)");
    }
    let (x, r) = match (kind, w) {
        (Shift::Shld, 32) => ("((uint64_t)a << 32) | b", "(x << n) >> 32"),
        (Shift::Shrd, 32) => ("((uint64_t)b << 32) | a", "x >> n"),
        (Shift::Shld, _) => (
            "((uint64_t)a << 32) | ((uint64_t)b << 16) | b",
            "(x << n) >> 32",
        ),
        _ => ("((uint64_t)b << 32) | ((uint64_t)b << 16) | a", "x >> n"),
    };
    c.line(&format!("uint64_t x = {x};"));
    c.line(&format!("{t} r = ({t})({r});"));
    c.line(&wr);
    c.flags(live, &flags::shift(kind, w, one));
    if runtime {
        c.close();
    }
    c.close();
    c.done()
}
