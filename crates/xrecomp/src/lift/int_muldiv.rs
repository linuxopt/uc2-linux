//! mul, imul (1/2/3 operands), div, idiv, cbw cwde cwd cdq.
//!
//! mul/imul set CF = OF = "the product does not fit the destination"; SF ZF
//! AF PF are undefined. div/idiv leave every flag undefined; a division the
//! CPU would fault on (#DE: divisor 0 or quotient overflow) calls
//! `uc2_unimpl(ctx, addr, "divide error")` and returns before any C
//! division, so the C never divides by zero or overflows.

use super::flags;
use super::int::{C, stype};
use super::operand::{bits, ctype, read, write};
use crate::liveness::Flags;
use iced_x86::{Instruction, Mnemonic};

/// One-operand `mul`/`imul`: AX = AL * src, DX:AX = AX * src or EDX:EAX =
/// EAX * src.
pub(super) fn mul1(i: &Instruction, live: Flags, signed: bool) -> Option<String> {
    let w = bits(i, 0)?;
    let s = read(i, 0, w)?;
    let mut c = C::new();
    c.open("");
    let overflow = match (w, signed) {
        (8, false) => {
            c.line(&format!(
                "uint16_t p = (uint16_t)((uint8_t)ctx->r[EAX] * {s});"
            ));
            c.line("ctx->r[EAX] = (ctx->r[EAX] & 0xFFFF0000u) | p;");
            "(p >> 8) != 0"
        }
        (8, true) => {
            c.line(&format!("int32_t p = (int8_t)ctx->r[EAX] * (int8_t){s};"));
            c.line("ctx->r[EAX] = (ctx->r[EAX] & 0xFFFF0000u) | (uint16_t)p;");
            "p != (int8_t)p"
        }
        (16, false) => {
            c.line(&format!(
                "uint32_t p = (uint32_t)(uint16_t)ctx->r[EAX] * {s};"
            ));
            c.line("ctx->r[EAX] = (ctx->r[EAX] & 0xFFFF0000u) | (uint16_t)p;");
            c.line("ctx->r[EDX] = (ctx->r[EDX] & 0xFFFF0000u) | (p >> 16);");
            "(p >> 16) != 0"
        }
        (16, true) => {
            c.line(&format!("int32_t p = (int16_t)ctx->r[EAX] * (int16_t){s};"));
            c.line("ctx->r[EAX] = (ctx->r[EAX] & 0xFFFF0000u) | (uint16_t)p;");
            c.line("ctx->r[EDX] = (ctx->r[EDX] & 0xFFFF0000u) | ((uint32_t)p >> 16);");
            "p != (int16_t)p"
        }
        (_, false) => {
            c.line(&format!("uint64_t p = (uint64_t)ctx->r[EAX] * {s};"));
            c.line("ctx->r[EAX] = (uint32_t)p;");
            c.line("ctx->r[EDX] = (uint32_t)(p >> 32);");
            "(p >> 32) != 0"
        }
        (_, true) => {
            c.line(&format!(
                "int64_t p = (int64_t)(int32_t)ctx->r[EAX] * (int32_t){s};"
            ));
            c.line("ctx->r[EAX] = (uint32_t)p;");
            c.line("ctx->r[EDX] = (uint32_t)((uint64_t)p >> 32);");
            "p != (int32_t)p"
        }
    };
    c.flags(live, &flags::mul(overflow));
    c.close();
    c.done()
}

/// `imul dst, src` and `imul dst, src, imm` (16/32-bit): the truncated
/// signed product.
pub(super) fn imul_n(i: &Instruction, live: Flags) -> Option<String> {
    let w = bits(i, 0)?;
    if w == 8 {
        return None;
    }
    let (x, y) = match i.op_count() {
        2 => (read(i, 0, w)?, read(i, 1, w)?),
        _ => (read(i, 1, w)?, read(i, 2, w)?),
    };
    let st = stype(w);
    let mut c = C::new();
    c.open("");
    c.line(&format!("int64_t p = (int64_t)({st}){x} * ({st}){y};"));
    c.line(&write(i, 0, w, &format!("({})p", ctype(w)))?);
    c.flags(live, &flags::mul(&format!("p != ({st})p")));
    c.close();
    c.done()
}

/// `div`/`idiv src`: AX / src8 → AL quotient, AH remainder; DX:AX / src16 →
/// AX, DX; EDX:EAX / src32 → EAX, EDX.
pub(super) fn div(i: &Instruction, signed: bool) -> Option<String> {
    let w = bits(i, 0)?;
    let s = read(i, 0, w)?;
    let fault = format!(
        "{{ uc2_unimpl(ctx, 0x{:08x}u, \"divide error\"); return; }}",
        i.ip() as u32
    );
    let mut c = C::new();
    c.open("");
    // (dividend type, divisor type, dividend expression)
    let (nt, dt, n) = match (w, signed) {
        (8, false) => ("uint32_t", "uint32_t", "(uint16_t)ctx->r[EAX]".to_string()),
        (8, true) => ("int32_t", "int32_t", "(int16_t)ctx->r[EAX]".to_string()),
        (16, _) => {
            let n = "((uint32_t)(uint16_t)ctx->r[EDX] << 16) | (uint16_t)ctx->r[EAX]";
            if signed {
                ("int32_t", "int32_t", format!("(int32_t)({n})"))
            } else {
                ("uint32_t", "uint32_t", n.to_string())
            }
        }
        _ => {
            let n = "((uint64_t)ctx->r[EDX] << 32) | ctx->r[EAX]";
            if signed {
                ("int64_t", "int64_t", format!("(int64_t)({n})"))
            } else {
                ("uint64_t", "uint64_t", n.to_string())
            }
        }
    };
    let d = if signed {
        format!("({}){s}", stype(w))
    } else {
        s
    };
    c.line(&format!("{nt} n = {n};"));
    c.line(&format!("{dt} d = {d};"));
    let check = if signed {
        let (lo, hi) = match w {
            8 => ("-128", "127"),
            16 => ("-32768", "32767"),
            _ => ("INT32_MIN", "INT32_MAX"),
        };
        // Short-circuit order keeps every C division defined.
        let min_n = if w == 32 { "INT64_MIN" } else { "INT32_MIN" };
        format!("d == 0 || (d == -1 && n == {min_n}) || n / d < {lo} || n / d > {hi}")
    } else {
        format!("d == 0 || (n >> {w}) >= d")
    };
    c.line(&format!("if ({check}) {fault}"));
    match w {
        8 => c.line(
            "ctx->r[EAX] = (ctx->r[EAX] & 0xFFFF0000u) | ((uint32_t)(uint8_t)(n % d) << 8) | (uint8_t)(n / d);",
        ),
        16 => {
            c.line("ctx->r[EAX] = (ctx->r[EAX] & 0xFFFF0000u) | (uint16_t)(n / d);");
            c.line("ctx->r[EDX] = (ctx->r[EDX] & 0xFFFF0000u) | (uint16_t)(n % d);");
        }
        _ => {
            c.line("ctx->r[EAX] = (uint32_t)(n / d);");
            c.line("ctx->r[EDX] = (uint32_t)(n % d);");
        }
    }
    c.close();
    c.done()
}

/// cbw cwde cwd cdq.
pub(super) fn extend(i: &Instruction) -> Option<String> {
    let s = match i.mnemonic() {
        Mnemonic::Cbw => {
            "ctx->r[EAX] = (ctx->r[EAX] & 0xFFFF0000u) | (uint16_t)(int8_t)ctx->r[EAX];"
        }
        Mnemonic::Cwde => "ctx->r[EAX] = (uint32_t)(int32_t)(int16_t)ctx->r[EAX];",
        Mnemonic::Cwd => {
            "ctx->r[EDX] = (ctx->r[EDX] & 0xFFFF0000u) | ((ctx->r[EAX] & 0x8000u) ? 0xFFFFu : 0u);"
        }
        _ => "ctx->r[EDX] = (uint32_t)((int32_t)ctx->r[EAX] >> 31);",
    };
    Some(format!("  {s}\n"))
}
