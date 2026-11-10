//! String instructions: `movs stos lods cmps scas` (8/16/32-bit, 32-bit
//! addressing) with `rep` (movs/stos/lods; F2 acts as rep there too) and
//! `repe`/`repne` (cmps/scas), honouring DF.
//!
//! Each lowering works on locals `s` (ESI), `t` (EDI), `n` (ECX) and the
//! step `d` (±element size by DF) and writes them back at the end. The
//! source `[esi]` takes its segment override (`fs:` adds `ctx->fs_base`);
//! the destination `es:[edi]` is flat.
//!
//! * `rep` forms are a `for (; n; n--)` loop. `rep movs` first tries a
//!   `memmove` fast path, taken only when DF = 0, neither range wraps the
//!   address space, and the destination does not start inside the source
//!   range above it (`(uint32_t)(t - from) >= len`): exactly the cases where
//!   memmove equals the CPU's element-by-element forward copy (a forward copy
//!   with `src < dst < src + len` replicates the leading elements instead).
//!   `rep stos` uses `memset` under DF = 0 when every byte of the value is
//!   the same.
//! * `repe`/`repne` cmps/scas run a `do … while` only when ECX != 0 and set
//!   the flags of the last comparison inside that guard: with ECX = 0 the
//!   flags are unchanged (liveness ruling R19 treats them as may-defs).

use super::flags;
use super::int::{C, trunc};
use super::operand::{ctype, reg_read, reg_write};
use crate::liveness::Flags;
use iced_x86::{Code, Instruction, OpKind, Register};

#[derive(Clone, Copy, PartialEq, Eq)]
enum Op {
    Movs,
    Stos,
    Lods,
    Cmps,
    Scas,
}

fn kind(i: &Instruction) -> Option<(Op, u32)> {
    use Code as K;
    Some(match i.code() {
        K::Movsb_m8_m8 => (Op::Movs, 8),
        K::Movsw_m16_m16 => (Op::Movs, 16),
        K::Movsd_m32_m32 => (Op::Movs, 32),
        K::Stosb_m8_AL => (Op::Stos, 8),
        K::Stosw_m16_AX => (Op::Stos, 16),
        K::Stosd_m32_EAX => (Op::Stos, 32),
        K::Lodsb_AL_m8 => (Op::Lods, 8),
        K::Lodsw_AX_m16 => (Op::Lods, 16),
        K::Lodsd_EAX_m32 => (Op::Lods, 32),
        K::Cmpsb_m8_m8 => (Op::Cmps, 8),
        K::Cmpsw_m16_m16 => (Op::Cmps, 16),
        K::Cmpsd_m32_m32 => (Op::Cmps, 32),
        K::Scasb_AL_m8 => (Op::Scas, 8),
        K::Scasw_AX_m16 => (Op::Scas, 16),
        K::Scasd_EAX_m32 => (Op::Scas, 32),
        _ => return None,
    })
}

/// True for the string instructions this module lowers (not SSE
/// `movsd`/`cmpsd`, which share the mnemonics).
pub(super) fn is_string(i: &Instruction) -> bool {
    kind(i).is_some()
}

/// C statements for string instruction `i`, or `None` for an unsupported
/// form (16-bit addressing, `gs:` source, a `lock` prefix).
pub(super) fn lift(i: &Instruction, live: Flags) -> Option<String> {
    let (op, w) = kind(i)?;
    let addr32 = (0..i.op_count()).all(|k| {
        matches!(
            i.op_kind(k),
            OpKind::Register | OpKind::MemorySegESI | OpKind::MemoryESEDI
        )
    });
    if !addr32 || i.has_lock_prefix() {
        return None;
    }
    let uses_s = matches!(op, Op::Movs | Op::Lods | Op::Cmps);
    let uses_t = op != Op::Lods;
    // The source address `[esi]` with its segment.
    let src = if !uses_s {
        String::new()
    } else {
        match i.memory_segment() {
            Register::FS => "(uint32_t)(ctx->fs_base + s)".to_string(),
            Register::DS | Register::ES | Register::SS | Register::CS => "s".to_string(),
            _ => return None,
        }
    };
    let acc = match w {
        8 => Register::AL,
        16 => Register::AX,
        _ => Register::EAX,
    };
    let (ty, m, size) = (ctype(w), format!("M{w}"), w / 8);
    let rep = i.has_rep_prefix() || i.has_repne_prefix();
    let counted = rep && matches!(op, Op::Movs | Op::Stos | Op::Lods);
    let compare = matches!(op, Op::Cmps | Op::Scas);
    let t = flags::sub(w);

    let mut c = C::new();
    c.open("");
    let mut locals = Vec::new();
    if rep {
        locals.push("n = ctx->r[ECX]".to_string());
    }
    locals.push(format!(
        "d = ctx->df ? {:#x}u : {size}u",
        size.wrapping_neg()
    ));
    if uses_s {
        locals.push("s = ctx->r[ESI]".into());
    }
    if uses_t {
        locals.push("t = ctx->r[EDI]".into());
    }
    c.line(&format!("uint32_t {};", locals.join(", ")));

    // One element: the statement(s) before the pointers advance.
    let step = match op {
        Op::Movs => format!("{m}(t) = {m}({src});"),
        Op::Stos => format!("{m}(t) = v;"),
        Op::Lods => reg_write(acc, &format!("{m}({src})"))?,
        Op::Cmps => format!("a = {m}({src}); b = {m}(t);"),
        Op::Scas => format!("b = {m}(t);"),
    };
    let advance = match (uses_s, uses_t) {
        (true, true) => "s += d; t += d;",
        (true, false) => "s += d;",
        _ => "t += d;",
    };
    if op == Op::Stos {
        c.line(&format!("{ty} v = {};", reg_read(acc)?));
    }

    if counted {
        fast_path(&mut c, op, w, &src);
        c.open("for (; n; n--)");
        c.line(&step);
        c.line(advance);
        c.close();
    } else if compare && rep {
        let a0 = if op == Op::Scas {
            reg_read(acc)?
        } else {
            "0".to_string()
        };
        c.line(&format!("{ty} a = {a0}, b = 0;"));
        let cont = if i.has_repe_prefix() { "==" } else { "!=" };
        c.open("if (n)");
        c.open("do");
        c.line(&step);
        c.line(&format!("{advance} n--;"));
        c.close_with(&format!("while (n && a {cont} b);"));
        compare_flags(&mut c, live, w, &t);
        c.close();
    } else if compare {
        // With no live flags only the pointers move.
        if flags::any_live(live, &t) {
            let a = match op {
                Op::Scas => reg_read(acc)?,
                _ => format!("{m}({src})"),
            };
            c.line(&format!("{ty} a = {a}, b = {m}(t);"));
            compare_flags(&mut c, live, w, &t);
        }
        c.line(advance);
    } else {
        c.line(&step);
        c.line(advance);
    }

    if uses_s {
        c.line("ctx->r[ESI] = s;");
    }
    if uses_t {
        c.line("ctx->r[EDI] = t;");
    }
    if rep {
        c.line(if counted {
            "ctx->r[ECX] = 0;"
        } else {
            "ctx->r[ECX] = n;"
        });
    }
    c.close();
    c.done()
}

/// `r` (when a live flag needs it) and the live flags of `a - b`.
fn compare_flags(c: &mut C, live: Flags, w: u32, t: &[flags::Template]) {
    if flags::uses(live, t, "r") {
        c.line(&format!("{} r = {};", ctype(w), trunc(w, "a - b")));
    }
    c.flags(live, t);
}

/// The memmove (movs) / memset (stos) fast path before a `rep` loop; it
/// does all the work and sets `n = 0` when it applies.
fn fast_path(c: &mut C, op: Op, w: u32, src: &str) {
    let size = w / 8;
    match op {
        Op::Movs => {
            c.line(&format!("uint64_t len = (uint64_t)n * {size}u;"));
            c.line(&format!("uint32_t from = {src};"));
            c.open(
                "if (!ctx->df && from + len <= 0x100000000ull && t + len <= 0x100000000ull \
                 && (uint32_t)(t - from) >= len)",
            );
            c.line("memmove(uc2_mem + t, uc2_mem + from, (size_t)len);");
            c.line("s += (uint32_t)len;");
            c.line("t += (uint32_t)len;");
            c.line("n = 0;");
            c.close();
        }
        Op::Stos => {
            let same = match w {
                8 => String::new(),
                16 => " && v == (uint16_t)((uint8_t)v * 0x101u)".into(),
                _ => " && v == (uint8_t)v * 0x01010101u".into(),
            };
            c.line(&format!("uint64_t len = (uint64_t)n * {size}u;"));
            c.open(&format!("if (!ctx->df && t + len <= 0x100000000ull{same})"));
            c.line("memset(uc2_mem + t, (uint8_t)v, (size_t)len);");
            c.line("t += (uint32_t)len;");
            c.line("n = 0;");
            c.close();
        }
        _ => {}
    }
}
