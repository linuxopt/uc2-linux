//! MMX lifting, plus the SSE1 integer instructions on MMX registers
//! (`pshufw pextrw pinsrw pmovmskb pminub pmaxub pminsw pmaxsw pavgb pavgw
//! psadbw pmulhuw movntq maskmovq`), onto the `guest.h` SSE/MMX helpers.
//!
//! MMi is bytes 0-7 of the physical x87 register `ctx->st[i]`
//! (`uc2_mm_get`/`uc2_mm_set`, R39); every instruction but `emms` starts
//! with `uc2_mmx_enter` (TOP = 0, all tags valid), `emms` is
//! `uc2_mmx_emms`. The integer operations are SSE2 intrinsics on the low
//! 64 bits of an XMM value (`uc2_mm_v`/`uc2_mm_q`), exact by construction.
//! The SSE2 forms on XMM registers that share these mnemonics are left to
//! `uc2_unimpl` (not P3 instructions).

use super::operand::{ea, is_mem, read, write};
use super::sse::{Out, mm};
use iced_x86::{Code, Instruction, Mnemonic, OpKind, Register};

/// The C expression of a two-operand instruction with `{a}` (destination)
/// and `{b}` (source) as `__m128i` values (the source of a shift is the
/// count).
fn binary(m: Mnemonic) -> Option<&'static str> {
    use Mnemonic as M;
    Some(match m {
        M::Packsswb => "uc2_mmx_packsswb({a}, {b})",
        M::Packssdw => "uc2_mmx_packssdw({a}, {b})",
        M::Packuswb => "uc2_mmx_packuswb({a}, {b})",
        M::Punpcklbw => "_mm_unpacklo_epi8({a}, {b})",
        M::Punpcklwd => "_mm_unpacklo_epi16({a}, {b})",
        M::Punpckldq => "_mm_unpacklo_epi32({a}, {b})",
        M::Punpckhbw => "uc2_mmx_punpckhbw({a}, {b})",
        M::Punpckhwd => "uc2_mmx_punpckhwd({a}, {b})",
        M::Punpckhdq => "uc2_mmx_punpckhdq({a}, {b})",
        M::Paddb => "_mm_add_epi8({a}, {b})",
        M::Paddw => "_mm_add_epi16({a}, {b})",
        M::Paddd => "_mm_add_epi32({a}, {b})",
        M::Paddsb => "_mm_adds_epi8({a}, {b})",
        M::Paddsw => "_mm_adds_epi16({a}, {b})",
        M::Paddusb => "_mm_adds_epu8({a}, {b})",
        M::Paddusw => "_mm_adds_epu16({a}, {b})",
        M::Psubb => "_mm_sub_epi8({a}, {b})",
        M::Psubw => "_mm_sub_epi16({a}, {b})",
        M::Psubd => "_mm_sub_epi32({a}, {b})",
        M::Psubsb => "_mm_subs_epi8({a}, {b})",
        M::Psubsw => "_mm_subs_epi16({a}, {b})",
        M::Psubusb => "_mm_subs_epu8({a}, {b})",
        M::Psubusw => "_mm_subs_epu16({a}, {b})",
        M::Pmullw => "_mm_mullo_epi16({a}, {b})",
        M::Pmulhw => "_mm_mulhi_epi16({a}, {b})",
        M::Pmulhuw => "_mm_mulhi_epu16({a}, {b})",
        M::Pmaddwd => "_mm_madd_epi16({a}, {b})",
        M::Pand => "_mm_and_si128({a}, {b})",
        M::Pandn => "_mm_andnot_si128({a}, {b})",
        M::Por => "_mm_or_si128({a}, {b})",
        M::Pxor => "_mm_xor_si128({a}, {b})",
        M::Pcmpeqb => "_mm_cmpeq_epi8({a}, {b})",
        M::Pcmpeqw => "_mm_cmpeq_epi16({a}, {b})",
        M::Pcmpeqd => "_mm_cmpeq_epi32({a}, {b})",
        M::Pcmpgtb => "_mm_cmpgt_epi8({a}, {b})",
        M::Pcmpgtw => "_mm_cmpgt_epi16({a}, {b})",
        M::Pcmpgtd => "_mm_cmpgt_epi32({a}, {b})",
        M::Pminub => "_mm_min_epu8({a}, {b})",
        M::Pmaxub => "_mm_max_epu8({a}, {b})",
        M::Pminsw => "_mm_min_epi16({a}, {b})",
        M::Pmaxsw => "_mm_max_epi16({a}, {b})",
        M::Pavgb => "_mm_avg_epu8({a}, {b})",
        M::Pavgw => "_mm_avg_epu16({a}, {b})",
        M::Psadbw => "_mm_sad_epu8({a}, {b})",
        // A 64-bit count: 16/32/64 and above clear (or sign-fill).
        M::Psllw => "_mm_sll_epi16({a}, {b})",
        M::Pslld => "_mm_sll_epi32({a}, {b})",
        M::Psllq => "_mm_sll_epi64({a}, {b})",
        M::Psrlw => "_mm_srl_epi16({a}, {b})",
        M::Psrld => "_mm_srl_epi32({a}, {b})",
        M::Psrlq => "_mm_srl_epi64({a}, {b})",
        M::Psraw => "_mm_sra_epi16({a}, {b})",
        M::Psrad => "_mm_sra_epi32({a}, {b})",
        _ => return None,
    })
}

/// The immediate-count form of a shift.
fn shift_imm(m: Mnemonic) -> Option<&'static str> {
    use Mnemonic as M;
    Some(match m {
        M::Psllw => "_mm_slli_epi16",
        M::Pslld => "_mm_slli_epi32",
        M::Psllq => "_mm_slli_epi64",
        M::Psrlw => "_mm_srli_epi16",
        M::Psrld => "_mm_srli_epi32",
        M::Psrlq => "_mm_srli_epi64",
        M::Psraw => "_mm_srai_epi16",
        M::Psrad => "_mm_srai_epi32",
        _ => return None,
    })
}

/// True for the instructions this module lowers (some forms of which may
/// still be unsupported, see [`lift`]).
pub(super) fn is_mmx(i: &Instruction) -> bool {
    use Mnemonic as M;
    binary(i.mnemonic()).is_some()
        || matches!(
            i.mnemonic(),
            M::Movd
                | M::Movq
                | M::Emms
                | M::Pshufw
                | M::Pextrw
                | M::Pinsrw
                | M::Pmovmskb
                | M::Movntq
                | M::Maskmovq
        )
}

const ENTER: &str = "uc2_mmx_enter(ctx);\n";

fn get(k: u32) -> String {
    format!("uc2_mm_get(ctx, {k})")
}

/// `uint64_t` C expression for source operand `op`: an MMX register or the
/// memory operand (`m32` zero-extended for `punpckl*`).
fn src(i: &Instruction, op: u32, o: &mut Out) -> Option<String> {
    if let Some(k) = mm(i, op) {
        return Some(get(k));
    }
    if i.op_kind(op) != OpKind::Memory {
        return None;
    }
    let a = o.ea(i)?;
    Some(match i.memory_size().size() {
        4 => format!("(uint64_t)M32({a})"),
        8 => format!("M64({a})"),
        _ => return None,
    })
}

/// MMi := `e` (a `__m128i` expression; its low 64 bits).
fn set(d: u32, e: &str) -> String {
    format!("{ENTER}uc2_mm_set(ctx, {d}, uc2_mm_q({e}));")
}

fn two(i: &Instruction, tmpl: &str) -> Option<String> {
    let d = mm(i, 0)?;
    let mut o = Out::default();
    let b = match i.op_kind(1) {
        OpKind::Immediate8 => {
            let f = shift_imm(i.mnemonic())?;
            let e = format!("{f}(uc2_mm_v({}), {})", get(d), i.immediate8());
            return Some(o.finish_block(&set(d, &e)));
        }
        _ => src(i, 1, &mut o)?,
    };
    let e = tmpl
        .replace("{a}", &format!("uc2_mm_v({})", get(d)))
        .replace("{b}", &format!("uc2_mm_v({b})"));
    Some(o.finish_block(&set(d, &e)))
}

fn movd_movq(i: &Instruction) -> Option<String> {
    let mut o = Out::default();
    let body = match i.code() {
        Code::Movd_mm_rm32 => format!(
            "{ENTER}uc2_mm_set(ctx, {}, (uint64_t){});",
            mm(i, 0)?,
            read(i, 1, 32)?
        ),
        Code::Movd_rm32_mm => format!(
            "{ENTER}{}",
            write(i, 0, 32, &format!("(uint32_t){}", get(mm(i, 1)?)))?
        ),
        Code::Movq_mm_mmm64 => {
            format!(
                "{ENTER}uc2_mm_set(ctx, {}, {});",
                mm(i, 0)?,
                src(i, 1, &mut o)?
            )
        }
        Code::Movq_mmm64_mm => {
            let v = get(mm(i, 1)?);
            match mm(i, 0) {
                Some(d) => format!("{ENTER}uc2_mm_set(ctx, {d}, {v});"),
                None => format!("{ENTER}M64({}) = {v};", o.ea(i)?),
            }
        }
        _ => return None,
    };
    Some(o.finish_block(&body))
}

/// pextrw r32, mm, imm8 (word imm & 3).
fn pextrw(i: &Instruction) -> Option<String> {
    let sh = 16 * (i.immediate8() & 3);
    let e = format!("(uint32_t)(uint16_t)({} >> {sh})", get(mm(i, 1)?));
    Some(format!("{ENTER}{}", write(i, 0, 32, &e)?))
}

/// pinsrw mm, r32/m16, imm8 (word imm & 3).
fn pinsrw(i: &Instruction) -> Option<String> {
    let d = mm(i, 0)?;
    let v = read(i, 1, if is_mem(i, 1) { 16 } else { 32 })?;
    let sh = 16 * (i.immediate8() & 3);
    Some(format!(
        "{ENTER}uc2_mm_set(ctx, {d}, ({} & ~(0xFFFFull << {sh})) | (uint64_t)(uint16_t){v} << {sh});",
        get(d)
    ))
}

/// maskmovq mm1, mm2: to `ds:[edi]` (or another segment).
fn maskmovq(i: &Instruction) -> Option<String> {
    if i.op_kind(0) != OpKind::MemorySegEDI {
        return None;
    }
    let a = match i.memory_segment() {
        Register::FS => "(uint32_t)(ctx->fs_base + ctx->r[EDI])",
        Register::DS | Register::ES | Register::SS | Register::CS => "ctx->r[EDI]",
        _ => return None,
    };
    let (v, m) = (get(mm(i, 1)?), get(mm(i, 2)?));
    Some(format!("{ENTER}uc2_mmx_maskmovq({a}, {v}, {m});"))
}

/// C statements for MMX instruction `i`, or `None` for an unsupported
/// form (an SSE2 form on XMM registers among them).
pub(super) fn lift(i: &Instruction) -> Option<String> {
    use Mnemonic as M;
    let xmm_operand =
        (0..i.op_count()).any(|k| i.op_kind(k) == OpKind::Register && i.op_register(k).is_xmm());
    if xmm_operand {
        return None;
    }
    let mut o = Out::default();
    let body = match i.mnemonic() {
        M::Emms => "uc2_mmx_emms(ctx);".to_string(),
        M::Movd | M::Movq => return movd_movq(i),
        M::Pshufw => {
            let (d, s) = (mm(i, 0)?, src(i, 1, &mut o)?);
            let e = format!("_mm_shufflelo_epi16(uc2_mm_v({s}), {})", i.immediate8());
            set(d, &e)
        }
        M::Pextrw => pextrw(i)?,
        M::Pinsrw => pinsrw(i)?,
        M::Pmovmskb => {
            let e = format!("(uint32_t)_mm_movemask_epi8(uc2_mm_v({}))", get(mm(i, 1)?));
            format!("{ENTER}{}", write(i, 0, 32, &e)?)
        }
        M::Movntq => {
            let v = get(mm(i, 1)?);
            format!("{ENTER}M64({}) = {v};", ea(i)?)
        }
        M::Maskmovq => maskmovq(i)?,
        m => return two(i, binary(m)?),
    };
    Some(o.finish_block(&body))
}
