use iced_x86::code_asm::*;
use xrecomp::discover::{Terminator, discover_snippet};

const VA: u32 = 0x0030_0000;

fn asm(f: impl FnOnce(&mut CodeAssembler)) -> Vec<u8> {
    let mut a = CodeAssembler::new(32).unwrap();
    f(&mut a);
    a.assemble(VA as u64).unwrap()
}

#[test]
fn straight_line_falls_into_exit() {
    let code = asm(|a| {
        a.mov(eax, ebx).unwrap();
        a.add(eax, ecx).unwrap();
    });
    let f = discover_snippet(&code, VA);
    assert_eq!(f.start, VA);
    assert_eq!(f.blocks.len(), 1);
    let b = &f.blocks[&VA];
    assert_eq!(b.insts.len(), 2);
    assert_eq!(b.term, Terminator::Exit);
}

#[test]
fn empty_snippet_is_a_single_exit_block() {
    let f = discover_snippet(&[], VA);
    assert_eq!(f.blocks.len(), 1);
    assert!(f.blocks[&VA].insts.is_empty());
    assert_eq!(f.blocks[&VA].term, Terminator::Exit);
}

#[test]
fn jump_to_end_is_exit() {
    // jmp short +1 (over the nop, to the end); nop.
    let code = [0xEB, 0x01, 0x90];
    let f = discover_snippet(&code, VA);
    assert_eq!(f.blocks.len(), 1, "the nop after the jmp is unreachable");
    assert_eq!(f.blocks[&VA].term, Terminator::Exit);
}

#[test]
fn branch_to_end_gets_a_synthetic_exit_block() {
    // je short +1 (to the end); nop.
    let code = [0x74, 0x01, 0x90];
    let end = VA + code.len() as u32;
    let f = discover_snippet(&code, VA);
    let Terminator::Branch { taken, not_taken } = f.blocks[&VA].term else {
        panic!("expected a branch: {:?}", f.blocks[&VA].term);
    };
    assert_eq!(taken, end);
    assert_eq!(f.blocks[&not_taken].term, Terminator::Exit);
    assert!(f.blocks[&end].insts.is_empty());
    assert_eq!(f.blocks[&end].term, Terminator::Exit);
}

#[test]
fn edge_outside_the_snippet_is_halt() {
    // jmp rel32 to 0x00400000.
    let mut code = vec![0xE9];
    code.extend_from_slice(&(0x0040_0000u32 - (VA + 5)).to_le_bytes());
    let f = discover_snippet(&code, VA);
    assert_eq!(f.blocks[&VA].term, Terminator::Halt);
}

#[test]
fn backward_loop_and_ret() {
    let code = asm(|a| {
        let mut top = a.create_label();
        a.set_label(&mut top).unwrap();
        a.dec(ecx).unwrap();
        a.jne(top).unwrap();
        a.ret().unwrap();
    });
    let f = discover_snippet(&code, VA);
    let Terminator::Branch { taken, not_taken } = f.blocks[&VA].term else {
        panic!("expected a branch");
    };
    assert_eq!(taken, VA);
    assert_eq!(f.blocks[&not_taken].term, Terminator::Ret { pop: 0 });
}

#[test]
fn truncated_instruction_is_halt() {
    // `mov eax, imm32` with only two immediate bytes present.
    let f = discover_snippet(&[0x90, 0xB8, 0x01, 0x02], VA);
    let b = &f.blocks[&VA];
    assert_eq!(b.insts.len(), 1);
    assert_eq!(b.term, Terminator::Halt);
}
