//! Jump-table recognition for `jmp dword ptr [reg*4 + table]`.
//!
//! The bound is found by decoding backwards from the `jmp`: instructions are
//! tried at each byte offset before an address and accepted only if they end
//! exactly there. This depends only on the bytes, so the same `jmp` always
//! yields the same table regardless of discovery order. MSVC schedules
//! unrelated instructions (e.g. spills) between `cmp`, `ja`, `movzx` and the
//! `jmp`; up to [`MAX_SKIP`] such instructions are skipped when they cannot
//! affect the pattern.

use super::{Table, ending_at};
use crate::image::Image;
use iced_x86::{
    Code, FlowControl, Instruction, InstructionInfoFactory, MemorySize, OpAccess, OpKind, Register,
    RflagsBits,
};
use std::collections::HashMap;

/// Largest case count accepted from a bound check, and the cap when no
/// bound is found.
const MAX_CASES: u32 = 1024;
/// Entries accepted below an unbounded table's displacement.
const MAX_BACK: u32 = 16;
/// Unrelated instructions skipped between two parts of the pattern.
const MAX_SKIP: u32 = 32;

enum Step<T> {
    Found(T),
    /// Neutral: keep searching before this instruction.
    Skip,
    Stop,
}

/// Depth-first search backwards from `end` for an instruction `step`
/// accepts, through at most `skips` neutral instructions. An address is
/// expanded again only with a larger remaining budget, which bounds the work
/// on ambiguous byte sequences.
fn find_before<T>(
    img: &dyn Image,
    end: u32,
    skips: u32,
    step: &mut impl FnMut(&Instruction) -> Step<T>,
) -> Option<T> {
    fn go<T>(
        img: &dyn Image,
        end: u32,
        skips: u32,
        step: &mut impl FnMut(&Instruction) -> Step<T>,
        seen: &mut HashMap<u32, u32>,
    ) -> Option<T> {
        if seen.get(&end).is_some_and(|&s| s >= skips) {
            return None;
        }
        seen.insert(end, skips);
        for i in ending_at(img, end) {
            match step(&i) {
                Step::Found(v) => return Some(v),
                Step::Skip if skips > 0 => {
                    if let Some(v) = go(img, i.ip32(), skips - 1, step, seen) {
                        return Some(v);
                    }
                }
                Step::Skip | Step::Stop => {}
            }
        }
        None
    }
    go(img, end, skips, step, &mut HashMap::new())
}

struct Neutral(InstructionInfoFactory);

impl Neutral {
    /// Straight-line instruction that does not write `reg` (any part of it)
    /// and, if `keep_flags`, does not modify the flags `ja` reads.
    fn check(&mut self, i: &Instruction, reg: Register, keep_flags: bool) -> bool {
        let ja_flags = RflagsBits::CF | RflagsBits::ZF;
        if i.flow_control() != FlowControl::Next
            || (keep_flags && i.rflags_modified() & ja_flags != 0)
        {
            return false;
        }
        !self.0.info(i).used_registers().iter().any(|u| {
            u.register().full_register32() == reg
                && !matches!(u.access(), OpAccess::Read | OpAccess::CondRead)
        })
    }
}

/// The constant in `reg` just before `end`: `mov reg, imm32`, or
/// `push imm` immediately followed by `pop reg` (a compact way compilers load
/// small constants), with only instructions that leave `reg` alone between it
/// and `end`.
fn reg_constant(img: &dyn Image, end: u32, reg: Register) -> Option<u32> {
    let mut info = InstructionInfoFactory::new();
    find_before(img, end, MAX_SKIP, &mut |i: &Instruction| {
        if i.code() == Code::Mov_r32_imm32 && i.op0_register() == reg {
            return Step::Found(i.immediate32());
        }
        if i.code() == Code::Pop_r32 && i.op0_register() == reg {
            let push = ending_at(img, i.ip32()).find(|p| matches!(p.code(), Code::Pushd_imm8 | Code::Pushd_imm32));
            return match push {
                Some(p) => Step::Found(p.immediate32()),
                None => Step::Stop,
            };
        }
        let writes = info.info(i).used_registers().iter().any(|u| {
            u.register().full_register32() == reg && !matches!(u.access(), OpAccess::Read | OpAccess::CondRead)
        });
        match i.flow_control() == FlowControl::Next && !writes {
            true => Step::Skip,
            false => Step::Stop,
        }
    })
}

/// `cmp reg, imm` … `ja default` ending at `end` → `imm + 1` cases. The
/// bound may also be a register holding a constant (`push 9; pop edi; cmp
/// eax, edi; ja`).
fn cmp_ja_bound(img: &dyn Image, n: &mut Neutral, end: u32, reg: Register) -> Option<u32> {
    let mut ja_step = |j: &Instruction| {
        if matches!(j.code(), Code::Ja_rel8_32 | Code::Ja_rel32_32) {
            let mut cmp_step = |c: &Instruction| {
                let is_cmp = matches!(
                    c.code(),
                    Code::Cmp_rm32_imm8 | Code::Cmp_rm32_imm32 | Code::Cmp_EAX_imm32
                ) && c.op0_kind() == OpKind::Register;
                let bound = if is_cmp && c.op0_register() == reg {
                    Some(c.immediate(1) as u32)
                } else if matches!(c.code(), Code::Cmp_rm32_r32 | Code::Cmp_r32_rm32)
                    && c.op0_kind() == OpKind::Register
                    && c.op1_kind() == OpKind::Register
                    && c.op0_register() == reg
                {
                    match reg_constant(img, c.ip32(), c.op1_register()) {
                        Some(v) => Some(v),
                        None => return Step::Stop,
                    }
                } else {
                    None
                };
                if let Some(imm) = bound {
                    return match imm < MAX_CASES {
                        true => Step::Found(imm + 1),
                        false => Step::Stop,
                    };
                }
                match n.check(c, reg, true) {
                    true => Step::Skip,
                    false => Step::Stop,
                }
            };
            return match find_before(img, j.ip32(), MAX_SKIP, &mut cmp_step) {
                Some(v) => Step::Found(v),
                None => Step::Stop,
            };
        }
        match n.check(j, reg, false) {
            true => Step::Skip,
            false => Step::Stop,
        }
    };
    find_before(img, end, MAX_SKIP, &mut ja_step)
}

/// `movzx idx, byte ptr [reg + btable]` → `(btable, reg)`.
fn movzx_byte_index(i: &Instruction, idx: Register) -> Option<(u32, Register)> {
    if i.code() != Code::Movzx_r32_rm8
        || i.op0_register() != idx
        || i.op1_kind() != OpKind::Memory
        || i.memory_size() != MemorySize::UInt8
    {
        return None;
    }
    let reg = match (i.memory_base(), i.memory_index(), i.memory_index_scale()) {
        (b, Register::None, _) if b != Register::None => b,
        (Register::None, x, 1) if x != Register::None => x,
        _ => return None,
    };
    Some((i.memory_displacement32(), reg))
}

fn read_u32(img: &dyn Image, va: u32) -> Option<u32> {
    Some(u32::from_le_bytes(img.read(va, 4)?.try_into().ok()?))
}

/// Byte-indexed bound: `(byte table, byte count, dword count)`.
fn byte_bound(
    img: &dyn Image,
    n: &mut Neutral,
    jmp: &Instruction,
    idx: Register,
) -> Option<(u32, u32, u32)> {
    let movzx = find_before(img, jmp.ip32(), MAX_SKIP, &mut |m: &Instruction| {
        if let Some(found) = movzx_byte_index(m, idx) {
            return Step::Found((m.ip32(), found));
        }
        match n.check(m, idx, false) {
            true => Step::Skip,
            false => Step::Stop,
        }
    });
    let (at, (btable, reg)) = movzx?;
    let count = cmp_ja_bound(img, n, at, reg)?;
    let bytes = img.read(btable, count as usize)?;
    Some((btable, count, *bytes.iter().max()? as u32 + 1))
}

pub(super) fn analyze(img: &dyn Image, jmp: &Instruction) -> Option<Table> {
    if jmp.code() != Code::Jmp_rm32
        || jmp.op0_kind() != OpKind::Memory
        || jmp.memory_base() != Register::None
        || jmp.memory_index() == Register::None
        || jmp.memory_index_scale() != 4
    {
        return None;
    }
    let idx = jmp.memory_index();
    let table = jmp.memory_displacement32();
    let mut n = Neutral(InstructionInfoFactory::new());
    let mut ranges = Vec::new();

    let count = match byte_bound(img, &mut n, jmp, idx) {
        Some((btable, bytes, count)) => {
            ranges.push(btable..btable + bytes);
            Some(count)
        }
        None => cmp_ja_bound(img, &mut n, jmp.ip32(), idx),
    };
    let code_at = |va: Option<u32>| {
        let v = read_u32(img, va?)?;
        img.is_code(v).then_some(v)
    };
    // `start` is the address of targets[0]: the displacement, or below it
    // for an unbounded table that is also indexed negatively.
    let (start, targets): (u32, Vec<u32>) = match count {
        Some(n) => (
            table,
            (0..n)
                .map(|k| read_u32(img, table.checked_add(4 * k)?))
                .collect::<Option<_>>()?,
        ),
        None => {
            // No bound check: the code pointers around the displacement. The
            // CRT's memcpy indexes some tables negatively (`neg ecx`, or
            // `sub ecx,4` / `jb`), so entries below it count too.
            let fwd: Vec<u32> = (0..MAX_CASES)
                .map_while(|k| code_at(table.checked_add(4 * k)))
                .collect();
            let mut back: Vec<u32> = (1..=MAX_BACK)
                .map_while(|k| code_at(table.checked_sub(4 * k)))
                .collect();
            back.reverse();
            let start = table - 4 * back.len() as u32;
            back.extend(fwd);
            (start, back)
        }
    };
    if targets.is_empty() {
        return None;
    }
    ranges.push(start..start + 4 * targets.len() as u32);
    Some(Table {
        table: start,
        targets,
        ranges,
    })
}
