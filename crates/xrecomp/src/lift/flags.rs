//! Per-flag C expression templates.
//!
//! Each template set maps a flag to a C expression over the lowered
//! instruction's temporaries: `a` (destination input), `b` (source input)
//! and `r` (result, already truncated to the operation width, all of the
//! same `uintN_t` type). The lifter assigns only the flags live after the
//! instruction (see [`assign`]).

use crate::liveness::Flags;

/// A flag and the C expression (0 or 1) that computes it.
pub type Template = (Flags, String);

/// The `GuestContext` field holding a single flag.
fn field(f: Flags) -> &'static str {
    match f {
        Flags::CF => "ctx->cf",
        Flags::PF => "ctx->pf",
        Flags::AF => "ctx->af",
        Flags::ZF => "ctx->zf",
        Flags::SF => "ctx->sf",
        Flags::OF => "ctx->of",
        Flags::DF => "ctx->df",
        _ => unreachable!("field() takes a single flag, got {f:?}"),
    }
}

/// PF: parity of the low byte of the result.
pub fn pf() -> String {
    "uc2_parity(r)".into()
}

/// AF: carry/borrow out of bit 3.
pub fn af() -> String {
    "((a ^ b ^ r) >> 4) & 1".into()
}

pub fn zf() -> String {
    "r == 0".into()
}

/// SF: the result's top bit at width `bits`.
pub fn sf(bits: u32) -> String {
    format!("(r >> {}) & 1", bits - 1)
}

/// `add` at width `bits` (8, 16 or 32).
pub fn add(bits: u32) -> Vec<Template> {
    vec![
        // Unsigned overflow: the truncated sum wrapped below an input.
        (Flags::CF, "r < a".into()),
        (Flags::PF, pf()),
        (Flags::AF, af()),
        (Flags::ZF, zf()),
        (Flags::SF, sf(bits)),
        // Signed overflow: inputs of equal sign, result of the other sign.
        (
            Flags::OF,
            format!("((~(a ^ b) & (a ^ r)) >> {}) & 1", bits - 1),
        ),
    ]
}

/// Assignment statements (one per line, with `indent`) for the templates
/// whose flag is in `live`.
pub fn assign(live: Flags, templates: &[Template], indent: &str) -> String {
    templates
        .iter()
        .filter(|(f, _)| live.contains(*f))
        .map(|(f, e)| format!("{indent}{} = {e};\n", field(*f)))
        .collect()
}
