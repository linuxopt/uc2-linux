//! C expressions for x86 condition codes (setcc, cmovcc, and jcc later),
//! computed from the `GuestContext` flag fields.

use iced_x86::ConditionCode;

/// The C condition (an `int` 0/1 expression, parenthesized where it is
/// compound) for `cc`, or `None` for `ConditionCode::None`. Only bitwise
/// operators on the 0/1 fields, so `if (…)` around it is warning-free.
pub fn cond_expr(cc: ConditionCode) -> Option<&'static str> {
    use ConditionCode as C;
    Some(match cc {
        C::None => return None,
        C::o => "ctx->of",
        C::no => "!ctx->of",
        C::b => "ctx->cf",
        C::ae => "!ctx->cf",
        C::e => "ctx->zf",
        C::ne => "!ctx->zf",
        C::be => "(ctx->cf | ctx->zf)",
        C::a => "!(ctx->cf | ctx->zf)",
        C::s => "ctx->sf",
        C::ns => "!ctx->sf",
        C::p => "ctx->pf",
        C::np => "!ctx->pf",
        C::l => "(ctx->sf ^ ctx->of)",
        C::ge => "!(ctx->sf ^ ctx->of)",
        C::le => "(ctx->zf | (ctx->sf ^ ctx->of))",
        C::g => "!(ctx->zf | (ctx->sf ^ ctx->of))",
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn every_condition_has_an_expression() {
        use ConditionCode as C;
        let all = [
            C::o,
            C::no,
            C::b,
            C::ae,
            C::e,
            C::ne,
            C::be,
            C::a,
            C::s,
            C::ns,
            C::p,
            C::np,
            C::l,
            C::ge,
            C::le,
            C::g,
        ];
        let exprs: std::collections::BTreeSet<_> =
            all.iter().map(|&c| cond_expr(c).unwrap()).collect();
        assert_eq!(exprs.len(), 16);
        assert_eq!(cond_expr(C::None), None);
    }
}
