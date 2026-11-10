//! Per-flag C expression templates.
//!
//! Each template set maps a flag to a C expression over the lowered
//! instruction's temporaries. The common ones, all of the operation's
//! `uintN_t` type: `a` (destination input), `b` (source input), `c` (carry
//! in, for adc/sbb) and `r` (result, already truncated to the operation
//! width). Sets that use others say so. The lifter assigns only the flags
//! live after the instruction (see [`assign`]). Flags the CPU leaves
//! undefined are not computed.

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

/// The most negative value at width `bits`, as a C literal.
fn min(bits: u32) -> String {
    format!("{:#x}u", 1u32 << (bits - 1))
}

/// PF ZF SF of `r`.
fn pzs(bits: u32) -> Vec<Template> {
    vec![(Flags::PF, pf()), (Flags::ZF, zf()), (Flags::SF, sf(bits))]
}

/// Templates for an add (`carry`: adc) at width `bits` (8, 16 or 32).
fn add_with(bits: u32, cf: &str) -> Vec<Template> {
    vec![
        (Flags::CF, cf.into()),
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

/// `add` (and `xadd`) at width `bits` (8, 16 or 32).
pub fn add(bits: u32) -> Vec<Template> {
    // Unsigned overflow: the truncated sum wrapped below an input.
    add_with(bits, "r < a")
}

/// `adc`: with a carry in, a wrapped sum can equal `a`.
pub fn adc(bits: u32) -> Vec<Template> {
    add_with(bits, "c ? r <= a : r < a")
}

fn sub_with(bits: u32, cf: &str) -> Vec<Template> {
    vec![
        (Flags::CF, cf.into()),
        (Flags::PF, pf()),
        (Flags::AF, af()),
        (Flags::ZF, zf()),
        (Flags::SF, sf(bits)),
        // Signed overflow: inputs of different sign, result's sign not a's.
        (
            Flags::OF,
            format!("(((a ^ b) & (a ^ r)) >> {}) & 1", bits - 1),
        ),
    ]
}

/// `sub`, `cmp` (and `cmpxchg`'s compare) at width `bits`.
pub fn sub(bits: u32) -> Vec<Template> {
    sub_with(bits, "a < b")
}

/// `sbb`: with a borrow in, `a == b` borrows too.
pub fn sbb(bits: u32) -> Vec<Template> {
    sub_with(bits, "c ? a <= b : a < b")
}

/// `and`, `or`, `xor`, `test`: CF = OF = 0; AF is undefined.
pub fn logic(bits: u32) -> Vec<Template> {
    let mut t = vec![(Flags::CF, "0".into()), (Flags::OF, "0".into())];
    t.extend(pzs(bits));
    t
}

/// `inc` (`r = a + 1`): CF is preserved.
pub fn inc(bits: u32) -> Vec<Template> {
    let mut t = vec![
        (Flags::AF, "(r & 0xFu) == 0".into()),
        (Flags::OF, format!("r == {}", min(bits))),
    ];
    t.extend(pzs(bits));
    t
}

/// `dec` (`r = a - 1`): CF is preserved.
pub fn dec(bits: u32) -> Vec<Template> {
    let mut t = vec![
        (Flags::AF, "(r & 0xFu) == 0xFu".into()),
        (Flags::OF, format!("a == {}", min(bits))),
    ];
    t.extend(pzs(bits));
    t
}

/// `neg` (`r = 0 - a`).
pub fn neg(bits: u32) -> Vec<Template> {
    let mut t = vec![
        (Flags::CF, "a != 0".into()),
        (Flags::AF, "((a ^ r) >> 4) & 1".into()),
        (Flags::OF, format!("a == {}", min(bits))),
    ];
    t.extend(pzs(bits));
    t
}

/// Shift and rotate kinds (see [`shift`]).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Shift {
    Shl,
    Shr,
    Sar,
    Rol,
    Ror,
    Rcl,
    Rcr,
    Shld,
    Shrd,
}

/// A shift or rotate at width `bits` by a non-zero count `n` (masked to 5
/// bits). Temporaries: `a` (input), `r` (result); for rcl/rcr `y`, the
/// `uint64_t` rotated (bits+1)-bit value with the new CF at bit `bits`; for
/// shld/shrd `x`, the `uint64_t` concatenation the result was taken from
/// (shld: `a:b` for 32-bit, `a:b:b` for 16-bit; shrd: `b:a`, `b:b:a`).
/// `one` adds OF, which the CPU defines only for a count of 1 (the lifter
/// passes it when the count is 1 or unknown). Shifts leave AF undefined;
/// rotates touch only CF and OF.
pub fn shift(kind: Shift, bits: u32, one: bool) -> Vec<Template> {
    let w = bits;
    let m = w - 1;
    let (cf, of) = match kind {
        Shift::Shl => (
            format!("(((uint64_t)a << n) >> {w}) & 1"),
            format!("((r >> {m}) ^ (((uint64_t)a << n) >> {w})) & 1"),
        ),
        Shift::Shr => ("(a >> (n - 1)) & 1".into(), format!("(a >> {m}) & 1")),
        Shift::Sar => (format!("((int{w}_t)a >> (n - 1)) & 1"), "0".into()),
        Shift::Rol => ("r & 1".into(), format!("((r >> {m}) ^ r) & 1")),
        Shift::Ror => (
            format!("(r >> {m}) & 1"),
            format!("((r >> {m}) ^ (r >> {})) & 1", w - 2),
        ),
        Shift::Rcl => (
            format!("(y >> {w}) & 1"),
            format!("((r >> {m}) ^ (y >> {w})) & 1"),
        ),
        Shift::Rcr => (
            format!("(y >> {w}) & 1"),
            format!("((r >> {m}) ^ (r >> {})) & 1", w - 2),
        ),
        // The last bit shifted out of the concatenation; a 16-bit count
        // above 16 clears CF on the host CPU (see `int_shift::double`).
        Shift::Shld if w == 32 => (
            "(x >> (64 - n)) & 1".into(),
            format!("((r ^ a) >> {m}) & 1"),
        ),
        Shift::Shld => (
            "n > 16 ? 0 : (x >> (48 - n)) & 1".into(),
            format!("((r ^ a) >> {m}) & 1"),
        ),
        Shift::Shrd if w == 32 => ("(x >> (n - 1)) & 1".into(), format!("((r ^ a) >> {m}) & 1")),
        Shift::Shrd => (
            "n > 16 ? 0 : (x >> (n - 1)) & 1".into(),
            format!("((r ^ a) >> {m}) & 1"),
        ),
    };
    let mut t = vec![(Flags::CF, cf)];
    if one {
        t.push((Flags::OF, of));
    }
    if !matches!(kind, Shift::Rol | Shift::Ror | Shift::Rcl | Shift::Rcr) {
        t.extend(pzs(bits));
    }
    t
}

/// `mul`/`imul`: CF = OF = `overflow` (a C expression); SF ZF AF PF are
/// undefined.
pub fn mul(overflow: &str) -> Vec<Template> {
    vec![(Flags::CF, overflow.into()), (Flags::OF, overflow.into())]
}

/// `bt`/`bts`/`btr`/`btc`: CF = bit `k` of `v`; the others but ZF are
/// undefined (ZF is preserved).
pub fn bt() -> Vec<Template> {
    vec![(Flags::CF, "(v >> k) & 1".into())]
}

/// `bsf`/`bsr`, `cmpxchg8b`: only ZF is defined; `zf` is its expression.
pub fn zf_only(zf: &str) -> Vec<Template> {
    vec![(Flags::ZF, zf.into())]
}

/// `sahf`: SF ZF AF PF CF from bits 7 6 4 2 0 of `h` (AH).
pub fn sahf() -> Vec<Template> {
    vec![
        (Flags::CF, "h & 1".into()),
        (Flags::PF, "(h >> 2) & 1".into()),
        (Flags::AF, "(h >> 4) & 1".into()),
        (Flags::ZF, "(h >> 6) & 1".into()),
        (Flags::SF, "(h >> 7) & 1".into()),
    ]
}

/// A single flag set to `expr` (clc, stc, cmc, cld, std).
pub fn one(flag: Flags, expr: &str) -> Vec<Template> {
    vec![(flag, expr.into())]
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

/// True if a live template's expression mentions the variable `var` (not
/// as part of another identifier or a member access).
pub fn uses(live: Flags, templates: &[Template], var: &str) -> bool {
    let ident = |c: char| c.is_ascii_alphanumeric() || c == '_';
    templates
        .iter()
        .filter(|(f, _)| live.contains(*f))
        .any(|(_, e)| {
            e.match_indices(var).any(|(k, _)| {
                let before = &e[..k];
                !before.ends_with(ident)
                    && !before.ends_with("->")
                    && !before.ends_with('.')
                    && !e[k + var.len()..].starts_with(ident)
            })
        })
}

/// True if any template's flag is in `live`.
pub fn any_live(live: Flags, templates: &[Template]) -> bool {
    templates.iter().any(|(f, _)| live.contains(*f))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn uses_matches_whole_identifiers_of_live_flags() {
        let t = sub(32);
        assert!(!uses(Flags::CF, &t, "r"), "CF of sub is a < b: {t:?}");
        assert!(uses(Flags::CF | Flags::ZF, &t, "r"));
        assert!(uses(Flags::PF, &t, "r"), "uc2_parity(r)");
        assert!(!uses(Flags::NONE, &t, "a"));
        let only = vec![(Flags::ZF, "ctx->r[EAX] == 0".to_string())];
        assert!(!uses(Flags::ZF, &only, "r"), "the r of ctx->r is not `r`");
    }
}
