//! C expressions for instruction operands.
//!
//! Every helper returns `None` for an operand form the lifter does not
//! support (segment/control/debug/FPU/vector registers, 16-bit addressing,
//! `gs:`), so the caller can fall back to `uc2_unimpl` instead of failing.

use iced_x86::{Instruction, OpKind, Register};

/// `(GuestContext index name, high byte)` for a general-purpose register:
/// AL/AX/EAX → `("EAX", false)`, AH → `("EAX", true)`.
fn gpr(r: Register) -> Option<(&'static str, bool)> {
    use Register as R;
    let names = ["EAX", "ECX", "EDX", "EBX", "ESP", "EBP", "ESI", "EDI"];
    let high = matches!(r, R::AH | R::CH | R::DH | R::BH);
    let idx = match r {
        R::AH => 0,
        R::CH => 1,
        R::DH => 2,
        R::BH => 3,
        _ if r.is_gpr8() || r.is_gpr16() || r.is_gpr32() => {
            r.full_register32().number() - R::EAX.number()
        }
        _ => return None,
    };
    Some((names[idx], high))
}

/// Width in bits of a GPR (8, 16 or 32).
fn gpr_bits(r: Register) -> u32 {
    r.size() as u32 * 8
}

/// `0x…u`: a C unsigned literal.
pub fn hex(v: u32) -> String {
    format!("{v:#x}u")
}

/// C expression for a 32-bit register's full value.
fn reg32(r: Register) -> Option<String> {
    if !r.is_gpr32() {
        return None;
    }
    Some(format!("ctx->r[{}]", gpr(r)?.0))
}

/// C expression (`uint32_t`) for the effective address of the instruction's
/// memory operand: base + index*scale + disp, wrapped to 32 bits. `fs:` adds
/// `ctx->fs_base`; `ds`/`ss`/`es`/`cs` are flat.
pub fn ea(i: &Instruction) -> Option<String> {
    match i.memory_segment() {
        Register::FS => address(i, Some("ctx->fs_base")),
        Register::DS | Register::SS | Register::ES | Register::CS => address(i, None),
        _ => None,
    }
}

/// The memory operand's offset without its segment base (what `lea`
/// computes): base + index*scale + disp, wrapped to 32 bits.
pub fn offset(i: &Instruction) -> Option<String> {
    address(i, None)
}

fn address(i: &Instruction, seg_base: Option<&str>) -> Option<String> {
    let mut terms: Vec<String> = seg_base.into_iter().map(str::to_string).collect();
    if i.memory_base() != Register::None {
        terms.push(reg32(i.memory_base())?);
    }
    if i.memory_index() != Register::None {
        let r = reg32(i.memory_index())?;
        match i.memory_index_scale() {
            1 => terms.push(r),
            s => terms.push(format!("{r} * {s}u")),
        }
    }
    let disp = i.memory_displacement32();
    let mut e = terms.join(" + ");
    if e.is_empty() {
        e = hex(disp);
    } else if disp > 0x8000_0000 {
        // A negative displacement reads better as a subtraction.
        e = format!("{e} - {}", hex(disp.wrapping_neg()));
    } else if disp != 0 {
        e = format!("{e} + {}", hex(disp));
    }
    Some(format!("(uint32_t)({e})"))
}

/// Width in bits of operand `op` (8, 16 or 32), if it is a GPR, memory or
/// immediate operand of one of those widths.
pub fn bits(i: &Instruction, op: u32) -> Option<u32> {
    let b = match i.op_kind(op) {
        OpKind::Register => {
            let r = i.op_register(op);
            gpr(r)?;
            gpr_bits(r)
        }
        OpKind::Memory => i.memory_size().size() as u32 * 8,
        OpKind::Immediate8 => 8,
        OpKind::Immediate16 | OpKind::Immediate8to16 => 16,
        OpKind::Immediate32 | OpKind::Immediate8to32 => 32,
        _ => return None,
    };
    matches!(b, 8 | 16 | 32).then_some(b)
}

/// The `uintN_t` C type for a width.
pub fn ctype(bits: u32) -> &'static str {
    match bits {
        8 => "uint8_t",
        16 => "uint16_t",
        _ => "uint32_t",
    }
}

/// C expression for a general-purpose register's value at its own width
/// (narrow registers cast to their `uintN_t`).
pub fn reg_read(r: Register) -> Option<String> {
    let (name, high) = gpr(r)?;
    Some(match (gpr_bits(r), high) {
        (32, _) => format!("ctx->r[{name}]"),
        (16, _) => format!("(uint16_t)ctx->r[{name}]"),
        (_, false) => format!("(uint8_t)ctx->r[{name}]"),
        (_, true) => format!("(uint8_t)(ctx->r[{name}] >> 8)"),
    })
}

/// C statement writing `expr` to a general-purpose register at its own
/// width, keeping the register's other bits.
pub fn reg_write(r: Register, expr: &str) -> Option<String> {
    let (name, high) = gpr(r)?;
    let reg = format!("ctx->r[{name}]");
    Some(match (gpr_bits(r), high) {
        (32, _) => format!("{reg} = {expr};"),
        (16, _) => format!("{reg} = ({reg} & 0xFFFF0000u) | (uint16_t)({expr});"),
        (_, false) => format!("{reg} = ({reg} & 0xFFFFFF00u) | (uint8_t)({expr});"),
        (_, true) => {
            format!("{reg} = ({reg} & 0xFFFF00FFu) | ((uint32_t)(uint8_t)({expr}) << 8);")
        }
    })
}

/// True if operand `op` is the memory operand.
pub fn is_mem(i: &Instruction, op: u32) -> bool {
    i.op_kind(op) == OpKind::Memory
}

/// C expression for reading operand `op` at width `bits`. Narrow register
/// and memory reads are cast to their `uintN_t`; immediates are masked.
pub fn read(i: &Instruction, op: u32, bits: u32) -> Option<String> {
    match i.op_kind(op) {
        OpKind::Register => {
            let r = i.op_register(op);
            if gpr_bits(r) != bits {
                return None;
            }
            reg_read(r)
        }
        OpKind::Memory => Some(format!("M{bits}({})", ea(i)?)),
        OpKind::Immediate8
        | OpKind::Immediate16
        | OpKind::Immediate32
        | OpKind::Immediate8to16
        | OpKind::Immediate8to32 => {
            let mask = if bits == 32 {
                u32::MAX
            } else {
                (1u32 << bits) - 1
            };
            Some(hex(i.immediate(op) as u32 & mask))
        }
        _ => None,
    }
}

/// C statement writing `expr` to operand `op` at width `bits`. Writes to
/// 8/16-bit registers keep the register's other bits.
pub fn write(i: &Instruction, op: u32, bits: u32, expr: &str) -> Option<String> {
    match i.op_kind(op) {
        OpKind::Register => {
            let r = i.op_register(op);
            if gpr_bits(r) != bits {
                return None;
            }
            reg_write(r, expr)
        }
        // UC2_ST* also tells the runtime about stores to hardware registers.
        OpKind::Memory => Some(format!("UC2_ST{bits}({}, {expr});", ea(i)?)),
        _ => None,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use iced_x86::{Decoder, DecoderOptions};

    fn dec(bytes: &[u8]) -> Instruction {
        Decoder::with_ip(32, bytes, 0x1000, DecoderOptions::NONE).decode()
    }

    #[test]
    fn ea_forms() {
        // mov eax, [ebx+esi*4-8]
        let i = dec(&[0x8B, 0x44, 0xB3, 0xF8]);
        assert_eq!(
            ea(&i).unwrap(),
            "(uint32_t)(ctx->r[EBX] + ctx->r[ESI] * 4u - 0x8u)"
        );
        // mov eax, fs:[0x18]
        let i = dec(&[0x64, 0xA1, 0x18, 0, 0, 0]);
        assert_eq!(ea(&i).unwrap(), "(uint32_t)(ctx->fs_base + 0x18u)");
        // mov eax, [0x00100020]
        let i = dec(&[0xA1, 0x20, 0, 0x10, 0]);
        assert_eq!(ea(&i).unwrap(), "(uint32_t)(0x100020u)");
        // mov eax, ss:[ebp] and es:[ecx]
        let i = dec(&[0x8B, 0x45, 0x00]);
        assert_eq!(ea(&i).unwrap(), "(uint32_t)(ctx->r[EBP])");
        let i = dec(&[0x26, 0x8B, 0x01]);
        assert_eq!(ea(&i).unwrap(), "(uint32_t)(ctx->r[ECX])");
        // gs: is unsupported
        let i = dec(&[0x65, 0x8B, 0x01]);
        assert_eq!(ea(&i), None);
        // 16-bit addressing (0x67) is unsupported: mov eax, [bx+si]
        let i = dec(&[0x67, 0x8B, 0x00]);
        assert_eq!(ea(&i), None);
        // lea ignores the segment: lea eax, fs:[ecx+4] and gs:[ecx]
        let i = dec(&[0x64, 0x8D, 0x41, 0x04]);
        assert_eq!(offset(&i).unwrap(), "(uint32_t)(ctx->r[ECX] + 0x4u)");
        let i = dec(&[0x65, 0x8D, 0x01]);
        assert_eq!(offset(&i).unwrap(), "(uint32_t)(ctx->r[ECX])");
    }

    #[test]
    fn narrow_registers() {
        // mov ah, cl
        let i = dec(&[0x88, 0xCC]);
        assert_eq!(read(&i, 1, 8).unwrap(), "(uint8_t)ctx->r[ECX]");
        assert_eq!(
            write(&i, 0, 8, "x").unwrap(),
            "ctx->r[EAX] = (ctx->r[EAX] & 0xFFFF00FFu) | ((uint32_t)(uint8_t)(x) << 8);"
        );
        // mov bh, dh: high bytes of EBX/EDX
        let i = dec(&[0x88, 0xF7]);
        assert_eq!(read(&i, 1, 8).unwrap(), "(uint8_t)(ctx->r[EDX] >> 8)");
        // mov si, di
        let i = dec(&[0x66, 0x89, 0xFE]);
        assert_eq!(bits(&i, 0), Some(16));
        assert_eq!(
            write(&i, 0, 16, "x").unwrap(),
            "ctx->r[ESI] = (ctx->r[ESI] & 0xFFFF0000u) | (uint16_t)(x);"
        );
    }

    #[test]
    fn unsupported_registers() {
        // mov ax, ds
        let i = dec(&[0x8C, 0xD8]);
        assert_eq!(read(&i, 1, 16), None);
        assert_eq!(bits(&i, 1), None);
    }

    #[test]
    fn immediates_are_masked_to_width() {
        // add eax, -1 (imm8 sign-extended)
        let i = dec(&[0x83, 0xC0, 0xFF]);
        assert_eq!(read(&i, 1, 32).unwrap(), "0xffffffffu");
        // add ax, -1 (imm8 sign-extended to 16)
        let i = dec(&[0x66, 0x83, 0xC0, 0xFF]);
        assert_eq!(read(&i, 1, 16).unwrap(), "0xffffu");
    }
}
