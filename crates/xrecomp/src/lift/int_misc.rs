//! mov movzx movsx lea xchg bswap, setcc cmovcc, bt bts btr btc bsf bsr,
//! push pop pushad popad pushfd popfd leave enter, xlatb, lahf sahf clc stc
//! cmc cld std.

use super::cond::cond_expr;
use super::flags::{self, Template};
use super::int::{C, stype};
use super::operand::{self, bits, ctype, ea, is_mem, read, write};
use crate::liveness::Flags;
use iced_x86::{Code, Instruction, Mnemonic, OpKind, Register};

pub(super) fn mov(i: &Instruction) -> Option<String> {
    let w = bits(i, 0)?;
    let src = read(i, 1, w)?;
    Some(format!("  {}\n", write(i, 0, w, &src)?))
}

/// movzx/movsx from an 8- or 16-bit source.
pub(super) fn movx(i: &Instruction, signed: bool) -> Option<String> {
    let (wd, ws) = (bits(i, 0)?, bits(i, 1)?);
    let src = read(i, 1, ws)?;
    let e = if signed {
        format!("({})({}){src}", ctype(wd), stype(ws))
    } else {
        src
    };
    Some(format!("  {}\n", write(i, 0, wd, &e)?))
}

/// `lea`: the operand's offset (no segment base, no memory access).
pub(super) fn lea(i: &Instruction) -> Option<String> {
    let w = bits(i, 0)?;
    Some(format!("  {}\n", write(i, 0, w, &operand::offset(i)?)?))
}

/// `xchg` of two registers (with memory it is atomic: `atomic::xchg`).
pub(super) fn xchg(i: &Instruction) -> Option<String> {
    let w = bits(i, 0)?;
    let (a, b) = (read(i, 0, w)?, read(i, 1, w)?);
    let mut c = C::new();
    c.open("");
    c.line(&format!("{} a = {a}, b = {b};", ctype(w)));
    c.line(&write(i, 0, w, "b")?);
    c.line(&write(i, 1, w, "a")?);
    c.close();
    c.done()
}

/// `bswap r32` (the 16-bit form is undefined).
pub(super) fn bswap(i: &Instruction) -> Option<String> {
    if bits(i, 0)? != 32 {
        return None;
    }
    let r = read(i, 0, 32)?;
    Some(format!(
        "  {}\n",
        write(i, 0, 32, &format!("__builtin_bswap32({r})"))?
    ))
}

pub(super) fn setcc(i: &Instruction) -> Option<String> {
    let cc = cond_expr(i.condition_code())?;
    Some(format!("  {}\n", write(i, 0, 8, cc)?))
}

/// `cmovcc dst, src` (16/32-bit).
pub(super) fn cmovcc(i: &Instruction) -> Option<String> {
    let cc = cond_expr(i.condition_code())?;
    let w = bits(i, 0)?;
    let src = read(i, 1, w)?;
    let mut c = C::new();
    c.open(&format!("if ({cc})"));
    c.line(&write(i, 0, w, &src)?);
    c.close();
    c.done()
}

/// `bt`/`bts`/`btr`/`btc dst, offset` (16/32-bit). An immediate offset is
/// masked to the width; a register offset with a register destination too.
/// With a memory destination a register offset is signed and selects the
/// word/dword at `ea + (offset >> log2(width)) * width/8`.
pub(super) fn bt(i: &Instruction, live: Flags) -> Option<String> {
    let w = bits(i, 0)?;
    let t = ctype(w);
    let op = i.mnemonic();
    let tm = flags::bt();
    if op == Mnemonic::Bt && !flags::any_live(live, &tm) {
        return Some(String::new());
    }
    let mut c = C::new();
    c.open("");
    // (value, bit index, whether the operand is the computed `ad` dword)
    let (v, k, at_ad) = match (i.op_kind(1), is_mem(i, 0)) {
        (OpKind::Register, true) => {
            let shift = if w == 32 { 5 } else { 4 };
            c.line(&format!("{t} o = {};", read(i, 1, w)?));
            c.line(&format!(
                "uint32_t ad = (uint32_t)({} + (uint32_t)(({})o >> {shift}) * {}u);",
                ea(i)?,
                stype(w),
                w / 8
            ));
            (format!("M{w}(ad)"), format!("o & {}u", w - 1), true)
        }
        (OpKind::Register, false) => (
            read(i, 0, w)?,
            format!("{} & {}u", read(i, 1, w)?, w - 1),
            false,
        ),
        (OpKind::Immediate8, _) => (
            read(i, 0, w)?,
            format!("{}u", i.immediate8() as u32 & (w - 1)),
            false,
        ),
        _ => return None,
    };
    c.line(&format!("{t} v = {v};"));
    c.line(&format!("unsigned k = {k};"));
    c.flags(live, &tm);
    let e = match op {
        Mnemonic::Bts => Some(format!("({t})(v | (1u << k))")),
        Mnemonic::Btr => Some(format!("({t})(v & ~(1u << k))")),
        Mnemonic::Btc => Some(format!("({t})(v ^ (1u << k))")),
        _ => None,
    };
    if let Some(e) = e {
        if at_ad {
            c.line(&format!("M{w}(ad) = {e};"));
        } else {
            c.line(&write(i, 0, w, &e)?);
        }
    }
    c.close();
    c.done()
}

/// `bsf`/`bsr dst, src` (16/32-bit): a zero source sets ZF and leaves the
/// destination unchanged; otherwise ZF = 0 and dst = the bit index.
pub(super) fn bsf(i: &Instruction, live: Flags) -> Option<String> {
    let w = bits(i, 0)?;
    if w == 8 {
        return None;
    }
    let src = read(i, 1, w)?;
    let idx = if i.mnemonic() == Mnemonic::Bsf {
        "__builtin_ctz(s)"
    } else {
        "31 - __builtin_clz(s)"
    };
    let mut c = C::new();
    c.open("");
    c.line(&format!("{} s = {src};", ctype(w)));
    c.open("if (s)");
    c.line(&write(i, 0, w, &format!("(uint32_t)({idx})"))?);
    c.close();
    c.flags(live, &flags::zf_only("s == 0"));
    c.close();
    c.done()
}

/// Stack operand width from the instruction's ESP adjustment (2 or 4 bytes).
fn stack_bits(i: &Instruction) -> Option<u32> {
    match i.stack_pointer_increment().unsigned_abs() {
        2 => Some(16),
        4 => Some(32),
        _ => None,
    }
}

/// `push src`: the source (including `esp` and `[esp+…]`) is read before
/// ESP is decremented; `push imm8` is already sign-extended by the decoder.
pub(super) fn push(i: &Instruction) -> Option<String> {
    let w = stack_bits(i)?;
    let src = read(i, 0, w)?;
    let mut c = C::new();
    c.open("");
    c.line(&format!("{} v = {src};", ctype(w)));
    c.line(&format!("ctx->r[ESP] -= {}u;", w / 8));
    c.line(&format!("M{w}(ctx->r[ESP]) = v;"));
    c.close();
    c.done()
}

/// `pop dst`: ESP is incremented before the destination is written, so
/// `pop esp` loads the popped value and `pop [esp+…]` addresses with the
/// incremented ESP.
pub(super) fn pop(i: &Instruction) -> Option<String> {
    let w = stack_bits(i)?;
    let wr = write(i, 0, w, "v")?;
    let mut c = C::new();
    c.open("");
    c.line(&format!("{} v = M{w}(ctx->r[ESP]);", ctype(w)));
    c.line(&format!("ctx->r[ESP] += {}u;", w / 8));
    c.line(&wr);
    c.close();
    c.done()
}

const PUSHAD_ORDER: [&str; 8] = ["EAX", "ECX", "EDX", "EBX", "ESP", "EBP", "ESI", "EDI"];

/// `pushad`: EAX ECX EDX EBX (original ESP) EBP ESI EDI.
pub(super) fn pushad() -> Option<String> {
    let mut c = C::new();
    c.open("");
    c.line("uint32_t s = ctx->r[ESP];");
    for (k, r) in PUSHAD_ORDER.iter().enumerate() {
        let v = if *r == "ESP" {
            "s".to_string()
        } else {
            format!("ctx->r[{r}]")
        };
        c.line(&format!("M32(s - {}u) = {v};", 4 * (k + 1)));
    }
    c.line("ctx->r[ESP] = s - 32u;");
    c.close();
    c.done()
}

/// `popad`: the reverse of pushad; the saved ESP is skipped.
pub(super) fn popad() -> Option<String> {
    let mut c = C::new();
    c.open("");
    c.line("uint32_t s = ctx->r[ESP];");
    for (k, r) in PUSHAD_ORDER.iter().enumerate() {
        if *r != "ESP" {
            c.line(&format!("ctx->r[{r}] = M32(s + {}u);", 28 - 4 * k));
        }
    }
    c.line("ctx->r[ESP] = s + 32u;");
    c.close();
    c.done()
}

/// `pushfd`: EFLAGS with VM and RF cleared in the image.
pub(super) fn pushfd() -> Option<String> {
    let mut c = C::new();
    c.open("");
    c.line("uint32_t v = uc2_eflags_get(ctx) & 0xFFFCFFFFu;");
    c.line("ctx->r[ESP] -= 4u;");
    c.line("M32(ctx->r[ESP]) = v;");
    c.close();
    c.done()
}

/// EFLAGS bits `popfd` loads: the status flags, DF, NT, AC and ID (what user
/// mode may change, minus TF; R27). The others (IF, IOPL, …) keep their
/// values; bit 1 stays set.
const POPFD_BITS: u32 = 0x0024_4CD5;

/// `popfd`. Xbox code runs in ring 0, where popfd also loads IF: the popped
/// IF goes to the runtime (`uc2_set_if`), which keeps it in `eflags_rest`
/// and gates preemption on it (cli/sti reach it through `uc2_privileged`).
pub(super) fn popfd(i: &Instruction) -> Option<String> {
    let mut c = C::new();
    c.open("");
    c.line("uint32_t v = M32(ctx->r[ESP]);");
    c.line("ctx->r[ESP] += 4u;");
    c.line(&format!(
        "uc2_eflags_set(ctx, (v & {m:#x}u) | (uc2_eflags_get(ctx) & ~{m:#x}u));",
        m = POPFD_BITS
    ));
    c.line(&format!(
        "uc2_set_if(ctx, 0x{:08x}u, (v >> 9) & 1u);",
        i.ip32()
    ));
    c.close();
    c.done()
}

/// `leave` (32-bit): ESP = EBP; pop EBP.
pub(super) fn leave(i: &Instruction) -> Option<String> {
    if i.code() != Code::Leaved {
        return None;
    }
    Some(
        "  ctx->r[ESP] = ctx->r[EBP];\n  ctx->r[EBP] = M32(ctx->r[ESP]);\n  ctx->r[ESP] += 4u;\n"
            .into(),
    )
}

/// `enter size, L` (32-bit), the nesting level L taken mod 32 as by the
/// CPU. As in the SDM: push EBP; frame = ESP; for k = 1..L-1 push the dword
/// at EBP - 4k; if L > 0 push frame; EBP = frame; ESP -= size. The copies
/// are sequential, so a slot pushed earlier is read back if it overlaps.
pub(super) fn enter(i: &Instruction) -> Option<String> {
    if i.code() != Code::Enterd_imm16_imm8 {
        return None;
    }
    let size = i.immediate16();
    let level = i.immediate8_2nd() & 31;
    let mut c = C::new();
    if level == 0 {
        c.line("ctx->r[ESP] -= 4u;");
        c.line("M32(ctx->r[ESP]) = ctx->r[EBP];");
        c.line("ctx->r[EBP] = ctx->r[ESP];");
        if size != 0 {
            c.line(&format!("ctx->r[ESP] -= {size:#x}u;"));
        }
        return c.done();
    }
    c.open("");
    c.line("uint32_t t = ctx->r[ESP] - 4u;");
    c.line("M32(t) = ctx->r[EBP];");
    c.line("uint32_t frame = t;");
    for k in 1..level as u32 {
        c.line("t -= 4u;");
        c.line(&format!(
            "M32(t) = M32((uint32_t)(ctx->r[EBP] - {:#x}u));",
            4 * k
        ));
    }
    c.line("t -= 4u;");
    c.line("M32(t) = frame;");
    c.line("ctx->r[EBP] = frame;");
    c.line(&format!("ctx->r[ESP] = t - {size:#x}u;"));
    c.close();
    c.done()
}

/// `xlatb` (32-bit addressing): AL = M8(<segment base> + EBX + AL), with
/// `fs:` honoured like any memory operand (`gs:` and `67` BX+AL are not
/// supported).
pub(super) fn xlatb(i: &Instruction) -> Option<String> {
    if i.code() != Code::Xlat_m8 || i.memory_base() != Register::EBX {
        return None;
    }
    let base = match i.memory_segment() {
        Register::FS => "ctx->fs_base + ",
        Register::DS | Register::ES | Register::SS | Register::CS => "",
        _ => return None,
    };
    Some(format!(
        "  ctx->r[EAX] = (ctx->r[EAX] & 0xFFFFFF00u) | M8((uint32_t)({base}ctx->r[EBX] + (uint8_t)ctx->r[EAX]));\n"
    ))
}

/// `lahf`: AH = SF ZF 0 AF 0 PF 1 CF.
pub(super) fn lahf() -> Option<String> {
    Some(
        "  ctx->r[EAX] = (ctx->r[EAX] & 0xFFFF00FFu) | ((uint32_t)((ctx->sf << 7) | (ctx->zf << 6) | (ctx->af << 4) | (ctx->pf << 2) | 2 | ctx->cf) << 8);\n"
            .into(),
    )
}

/// An instruction that only sets flags (sahf clc stc cmc cld std), with an
/// optional declaration the templates read.
pub(super) fn flag_op(live: Flags, t: &[Template], decl: Option<&str>) -> Option<String> {
    if !flags::any_live(live, t) {
        return Some(String::new());
    }
    let mut c = C::new();
    c.open("");
    if let Some(d) = decl {
        c.line(d);
    }
    c.flags(live, t);
    c.close();
    c.done()
}
