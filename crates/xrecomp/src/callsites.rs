//! Kernel call sites with the number of stack arguments pushed before them
//! (`kernel_call_sites` in `report.json`), so the runtime's export table can be
//! checked against the original x86 call sites (R7).
//!
//! A site is
//! * `call [slot]` with `slot` a kernel thunk slot,
//! * `call reg` where `reg` was loaded from a kernel thunk slot earlier in the
//!   same basic block (`mov reg,[slot]; call reg`), and
//! * `call rel32` to an import stub, a function whose first instruction is
//!   `jmp [slot]`.
//!
//! `pushes` is the net number of 32-bit pushes since the start of the basic
//! block or the last call instruction, whichever is later: `push` of an
//! immediate, register or memory operand counts 1, `pushfd` 1, `pushad` 8,
//! `sub esp,4k` counts k, `pop` and `add esp,4k` subtract. Two kinds of stack
//! adjustment are not arguments and do not count:
//! * `push ebx/esi/edi/ebp` when nothing earlier in the function (by address)
//!   wrote that register: a save of the caller's value, popped at the exit;
//! * `sub esp,imm` in a function that sets up an `ebp` frame (`mov ebp,esp`):
//!   the locals, and `push ecx` directly after `mov ebp,esp` (or after another
//!   such push), the compilers' idiom for 4 or 8 bytes of locals.
//!
//! A site's arguments pushed in an earlier block are not seen, which is why the
//! consumer takes the modal value over all sites of an ordinal.

use crate::discover::{Function, Program};
use iced_x86::{Code, FlowControl, Instruction, Mnemonic, OpKind, Register};
use serde::Serialize;
use std::collections::BTreeMap;

#[derive(Debug, Clone, PartialEq, Eq, Serialize)]
pub struct CallSite {
    pub ord: u32,
    /// Address of the call instruction, `0x%08x`.
    pub site: String,
    pub pushes: i32,
}

fn absolute_mem(i: &Instruction, op: u32) -> Option<u32> {
    (i.op_kind(op) == OpKind::Memory
        && i.memory_base() == Register::None
        && i.memory_index() == Register::None
        && i.memory_segment() == Register::DS)
        .then(|| i.memory_displacement32())
}

/// Stack-pointer effect of `i` in 32-bit slots (pushes positive), when it is
/// one of the forms that matter.
fn push_delta(i: &Instruction) -> i32 {
    match i.code() {
        Code::Push_r32 | Code::Pushd_imm32 | Code::Pushd_imm8 | Code::Push_rm32 | Code::Pushfd => 1,
        Code::Pushad => 8,
        Code::Pop_r32 | Code::Pop_rm32 | Code::Popfd => -1,
        Code::Popad => -8,
        Code::Sub_rm32_imm8 | Code::Sub_rm32_imm32 if i.op0_register() == Register::ESP => {
            (i.immediate(1) as i32) / 4
        }
        Code::Add_rm32_imm8 | Code::Add_rm32_imm32 if i.op0_register() == Register::ESP => {
            -((i.immediate(1) as i32) / 4)
        }
        _ => 0,
    }
}

/// First address at which each callee-saved register is written, and whether
/// the function sets up an `ebp` frame.
fn function_facts(f: &Function) -> (BTreeMap<Register, u32>, bool) {
    let mut first_write: BTreeMap<Register, u32> = BTreeMap::new();
    let mut framed = false;
    for b in f.blocks.values() {
        for i in &b.insts {
            if i.code() == Code::Mov_r32_rm32
                && i.op0_register() == Register::EBP
                && i.op1_register() == Register::ESP
                || i.code() == Code::Mov_rm32_r32
                    && i.op0_register() == Register::EBP
                    && i.op1_register() == Register::ESP
            {
                framed = true;
            }
            if i.op0_kind() == OpKind::Register
                && !matches!(
                    i.mnemonic(),
                    Mnemonic::Cmp | Mnemonic::Test | Mnemonic::Push
                )
            {
                let r = i.op0_register().full_register32();
                if matches!(
                    r,
                    Register::EBX | Register::ESI | Register::EDI | Register::EBP
                ) {
                    let e = first_write.entry(r).or_insert(u32::MAX);
                    *e = (*e).min(i.ip32());
                }
            }
        }
    }
    (first_write, framed)
}

/// The kernel ordinal an import stub at `f` jumps through, if it is one.
fn stub_ordinal(f: &Function, slots: &BTreeMap<u32, u32>) -> Option<u32> {
    let first = f.blocks.get(&f.start)?.insts.first()?;
    if first.code() != Code::Jmp_rm32 {
        return None;
    }
    slots.get(&absolute_mem(first, 0)?).copied()
}

/// Every kernel call site of `p`, sorted by address. `slots` maps thunk slot
/// address to ordinal ([`crate::lift::kernel_slots_from_xbe`]).
pub fn kernel_call_sites(p: &Program, slots: &BTreeMap<u32, u32>) -> Vec<CallSite> {
    let stubs: BTreeMap<u32, u32> = p
        .functions
        .values()
        .filter_map(|f| stub_ordinal(f, slots).map(|o| (f.start, o)))
        .collect();
    let mut out = Vec::new();
    for f in p.functions.values() {
        let (first_write, framed) = function_facts(f);
        for b in f.blocks.values() {
            let mut pushes = 0i32;
            // Registers currently holding a kernel thunk slot's value.
            let mut loaded: BTreeMap<Register, u32> = BTreeMap::new();
            // Directly after `mov ebp,esp` / a locals-allocating `push ecx`.
            let mut after_frame = false;
            for i in &b.insts {
                let ord = match i.code() {
                    Code::Call_rm32 => match i.op0_kind() {
                        OpKind::Memory => absolute_mem(i, 0).and_then(|k| slots.get(&k).copied()),
                        OpKind::Register => loaded.get(&i.op0_register()).copied(),
                        _ => None,
                    },
                    Code::Call_rel32_32 => stubs.get(&i.near_branch32()).copied(),
                    _ => None,
                };
                if let Some(ord) = ord {
                    out.push(CallSite {
                        ord,
                        site: format!("0x{:08x}", i.ip32()),
                        pushes,
                    });
                }
                if matches!(
                    i.flow_control(),
                    FlowControl::Call | FlowControl::IndirectCall
                ) {
                    pushes = 0;
                    loaded.clear();
                    continue;
                }
                let is_save = i.code() == Code::Push_r32
                    && matches!(
                        i.op0_register(),
                        Register::EBX | Register::ESI | Register::EDI | Register::EBP
                    )
                    && first_write
                        .get(&i.op0_register())
                        .is_none_or(|&w| w > i.ip32());
                let is_locals = framed
                    && (matches!(i.code(), Code::Sub_rm32_imm8 | Code::Sub_rm32_imm32)
                        && i.op0_register() == Register::ESP
                        || after_frame
                            && i.code() == Code::Push_r32
                            && i.op0_register() == Register::ECX);
                after_frame = is_locals && i.code() == Code::Push_r32
                    || i.op0_register() == Register::EBP
                        && i.op1_register() == Register::ESP
                        && matches!(i.code(), Code::Mov_r32_rm32 | Code::Mov_rm32_r32);
                if !is_save && !is_locals {
                    pushes += push_delta(i);
                }
                // Track `mov reg32, [slot]` and forget any other write to a register.
                if i.code() == Code::Mov_r32_rm32
                    && let Some(ord) = absolute_mem(i, 1).and_then(|k| slots.get(&k).copied())
                {
                    loaded.insert(i.op0_register().full_register32(), ord);
                } else if i.op0_kind() == OpKind::Register
                    && !matches!(
                        i.mnemonic(),
                        Mnemonic::Cmp | Mnemonic::Test | Mnemonic::Push
                    )
                {
                    loaded.remove(&i.op0_register().full_register32());
                }
            }
        }
    }
    out.sort_by(|a, b| a.site.cmp(&b.site));
    out
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::discover::{Block, Terminator};
    use iced_x86::{Decoder, DecoderOptions};

    fn block(start: u32, bytes: &[u8], term: Terminator) -> Block {
        let mut d = Decoder::with_ip(32, bytes, start as u64, DecoderOptions::NONE);
        let mut insts = Vec::new();
        while d.can_decode() {
            insts.push(d.decode());
        }
        Block { start, insts, term }
    }

    fn func(start: u32, bytes: &[u8], term: Terminator) -> Function {
        Function {
            start,
            blocks: BTreeMap::from([(start, block(start, bytes, term))]),
        }
    }

    #[test]
    fn counts_pushes_before_kernel_calls() {
        let slots = BTreeMap::from([(0x39d460u32, 187u32), (0x39d464, 219)]);
        // f_2000: jmp [0x39d464]  (import stub for ordinal 219)
        let stub = func(
            0x2000,
            &[0xFF, 0x25, 0x64, 0xD4, 0x39, 0x00],
            Terminator::IndirectJump,
        );
        let caller = func(
            0x1000,
            &[
                0x6A,
                0x00, //             push 0           (before the first call: not counted)
                0xFF, 0x15, 0x60, 0xD4, 0x39, 0x00, // call [0x39d460]   ord 187, 1 push
                0x50, //                   push eax
                0x6A, 0x01, //             push 1
                0x68, 0x00, 0x01, 0x00, 0x00, // push 0x100
                0x83, 0xEC, 0x08, //       sub esp, 8       (2 more)
                0x6A, 0x05, //             push 5
                0x58, //                   pop eax          (-1)
                0xE8, 0xE5, 0x0F, 0x00, 0x00, // call 0x2000 (stub, ord 219): 1+1+1+2+1-1 = 5
                0x8B, 0x35, 0x64, 0xD4, 0x39, 0x00, // mov esi, [0x39d464]
                0x51, //                   push ecx
                0xFF, 0xD6, //             call esi          ord 219, 1 push
                0x8B, 0xC6, //             mov eax, esi
                0xFF,
                0xD0, //             call eax          not a kernel call (eax was overwritten)
                0xC3,
            ],
            Terminator::Ret { pop: 0 },
        );
        // f_3000: an ebp-framed function. Saves of esi/edi and the locals do not
        // count; a push of esi after it was written does.
        let framed = func(
            0x3000,
            &[
                0x55, //                   push ebp
                0x8B, 0xEC, //             mov ebp, esp
                0x81, 0xEC, 0x20, 0x01, 0x00, 0x00, // sub esp, 0x120   (locals)
                0x56, //                   push esi          (save)
                0x6A, 0x01, //             push 1
                0xFF, 0x15, 0x60, 0xD4, 0x39, 0x00, // call [0x39d460]  ord 187: 1 push
                0x8B, 0xF0, //             mov esi, eax
                0x56, //                   push esi          (argument now)
                0x6A, 0x02, //             push 2
                0xFF, 0x15, 0x60, 0xD4, 0x39, 0x00, // call [0x39d460]  ord 187: 2 pushes
                0xC3,
            ],
            Terminator::Ret { pop: 0 },
        );
        // f_4000: `push ecx` twice after the frame setup is locals; a later one is not.
        let ecx = func(
            0x4000,
            &[
                0x55, 0x8B, 0xEC, //       push ebp; mov ebp, esp
                0x51, 0x51, //             push ecx; push ecx   (locals)
                0x6A, 0x00, //             push 0
                0x51, //                   push ecx            (argument)
                0xFF, 0x15, 0x60, 0xD4, 0x39, 0x00, // call [0x39d460]: 2 pushes
                0xC3,
            ],
            Terminator::Ret { pop: 0 },
        );
        let p = Program {
            functions: BTreeMap::from([
                (0x1000, caller),
                (0x2000, stub),
                (0x3000, framed),
                (0x4000, ecx),
            ]),
            ..Default::default()
        };
        let got = kernel_call_sites(&p, &slots);
        let t: Vec<(u32, &str, i32)> = got
            .iter()
            .map(|s| (s.ord, s.site.as_str(), s.pushes))
            .collect();
        assert_eq!(
            t,
            vec![
                (187, "0x00001002", 1),
                (219, "0x00001016", 5),
                (219, "0x00001022", 1),
                (187, "0x0000300c", 1),
                (187, "0x00003017", 2),
                (187, "0x00004008", 2),
            ]
        );
    }
}
