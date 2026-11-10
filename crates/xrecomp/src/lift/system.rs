//! System and privileged instructions (Xbox titles run in ring 0), lowered
//! to runtime calls (`ADDR` is the instruction's address):
//!
//! * `cpuid` → `uc2_cpuid(ctx);`; `rdtsc` → `uc2_rdtsc(ctx)` split into
//!   EDX:EAX.
//! * `in`/`out` → `ctx->eip = ADDR; uc2_port_in/uc2_port_out(ctx, ADDR,
//!   port, size);` (value in AL/AX/EAX, port an imm8 or DX).
//! * `sgdt`/`sidt m` → `uc2_store_table(ctx, ADDR, ea, 0/1);`.
//! * `int imm8` → `uc2_interrupt(ctx, ADDR, imm);` (execution continues).
//!   `int 2Dh` immediately followed by `int3` (CC) is one unit: the same
//!   call, then execution continues after the CC (ADDR + 3); nothing is
//!   emitted for the CC (R56).
//! * `cli sti hlt ins* outs* wbinvd invd invlpg rdmsr wrmsr lgdt lidt lldt
//!   sldt ltr str lmsw smsw clts` → `uc2_privileged(ctx, ADDR,
//!   "<Mnemonic>");` and `mov crN/drN` → the same with the iced `Code` name
//!   (`Mov_cr_r32`, `Mov_r32_cr`, `Mov_dr_r32`, `Mov_r32_dr`) so the
//!   direction is known; the runtime decodes the operands at ADDR. `hlt`
//!   also ends the path (discovery's `Halt`).
//! * `mov sreg, r/m` and `mov r/m, sreg` → `uc2_privileged` with the `Code`
//!   name (`Mov_Sreg_r32m16`, `Mov_Sreg_rm16`, `Mov_r32m16_Sreg`,
//!   `Mov_rm16_Sreg`). The lifted code does not write the destination of a
//!   segment-register read (the guest's segments are flat and `fs:` is
//!   `ctx->fs_base`); the runtime may, as it decodes the operands at ADDR.
//! * Far jumps are block terminators (see `control`): `jmp far sel:off`
//!   (`Jmp_ptr1632`) and `jmp far m16:32` (`Jmp_m1632`) call
//!   `uc2_privileged` with the `Code` name, then continue at the offset.

use super::operand::{ea, hex};
use iced_x86::{Code, Instruction, Mnemonic, OpKind, Register};
use std::fmt::Write as _;

/// The `uc2_privileged` name of `i`, if it is lowered to that call.
fn privileged(i: &Instruction) -> Option<String> {
    use Mnemonic as M;
    match i.code() {
        Code::Mov_cr_r32
        | Code::Mov_r32_cr
        | Code::Mov_dr_r32
        | Code::Mov_r32_dr
        | Code::Mov_r32m16_Sreg
        | Code::Mov_rm16_Sreg
        | Code::Mov_Sreg_r32m16
        | Code::Mov_Sreg_rm16 => {
            return Some(format!("{:?}", i.code()));
        }
        _ => {}
    }
    matches!(
        i.mnemonic(),
        M::Cli
            | M::Sti
            | M::Hlt
            | M::Insb
            | M::Insw
            | M::Insd
            | M::Outsb
            | M::Outsw
            | M::Outsd
            | M::Wbinvd
            | M::Invd
            | M::Invlpg
            | M::Rdmsr
            | M::Wrmsr
            | M::Lgdt
            | M::Lidt
            | M::Lldt
            | M::Sldt
            | M::Ltr
            | M::Str
            | M::Lmsw
            | M::Smsw
            | M::Clts
    )
    .then(|| format!("{:?}", i.mnemonic()))
}

/// True for the instructions this module lowers.
pub(super) fn is_system(i: &Instruction) -> bool {
    use Mnemonic as M;
    matches!(
        i.mnemonic(),
        M::Cpuid | M::Rdtsc | M::In | M::Out | M::Sgdt | M::Sidt
    ) || i.code() == Code::Int_imm8
        || privileged(i).is_some()
}

/// C statements for system instruction `i`, or `None` for an unsupported
/// operand form.
pub(super) fn lift(i: &Instruction) -> Option<String> {
    let addr = i.ip32();
    let mut s = String::new();
    match i.mnemonic() {
        Mnemonic::Cpuid => s.push_str("  uc2_cpuid(ctx);\n"),
        Mnemonic::Rdtsc => s.push_str(
            "  {\n    uint64_t t = uc2_rdtsc(ctx);\n    ctx->r[EAX] = (uint32_t)t;\n    \
             ctx->r[EDX] = (uint32_t)(t >> 32);\n  }\n",
        ),
        Mnemonic::In | Mnemonic::Out => {
            let (f, acc, port) = match i.mnemonic() {
                Mnemonic::In => ("uc2_port_in", 0, 1),
                _ => ("uc2_port_out", 1, 0),
            };
            if i.op_kind(acc) != OpKind::Register {
                return None;
            }
            let size = i.op_register(acc).size();
            let port = match i.op_kind(port) {
                OpKind::Immediate8 => hex(i.immediate8() as u32),
                OpKind::Register if i.op_register(port) == Register::DX => {
                    "(uint16_t)ctx->r[EDX]".to_string()
                }
                _ => return None,
            };
            let _ = writeln!(s, "  ctx->eip = 0x{addr:08x}u;");
            let _ = writeln!(s, "  {f}(ctx, 0x{addr:08x}u, {port}, {size});");
        }
        Mnemonic::Sgdt | Mnemonic::Sidt => {
            let which = (i.mnemonic() == Mnemonic::Sidt) as u32;
            let _ = writeln!(
                s,
                "  uc2_store_table(ctx, 0x{addr:08x}u, {}, {which});",
                ea(i)?
            );
        }
        _ if i.code() == Code::Int_imm8 => {
            let _ = writeln!(
                s,
                "  uc2_interrupt(ctx, 0x{addr:08x}u, {});",
                hex(i.immediate8() as u32)
            );
        }
        _ => {
            let what = privileged(i)?;
            let _ = writeln!(s, "  uc2_privileged(ctx, 0x{addr:08x}u, \"{what}\");");
        }
    }
    Some(s)
}
