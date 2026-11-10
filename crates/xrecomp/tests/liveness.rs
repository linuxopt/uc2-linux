use iced_x86::code_asm::*;
use xrecomp::discover::{Function, discover};
use xrecomp::image::TestImage;
use xrecomp::liveness::{Flags, analyze};

const CODE: u32 = 0x10000;
const DATA: u32 = 0x20000;

/// Assembles at CODE; `f` receives the assembler. Returns the code bytes and
/// the address of each instruction (in emission order) via a decode pass.
fn build(data: Vec<u8>, f: impl FnOnce(&mut CodeAssembler)) -> (Function, Vec<u32>) {
    let mut a = CodeAssembler::new(32).unwrap();
    f(&mut a);
    let code = a.assemble(CODE as u64).unwrap();
    let img = TestImage {
        code: vec![(CODE, code.clone())],
        data: if data.is_empty() {
            vec![]
        } else {
            vec![(DATA, data)]
        },
        entry: CODE,
    };
    let p = discover(&img, &[], &[]);
    let func = p.functions.get(&CODE).expect("entry function").clone();
    let addrs: Vec<u32> = func
        .blocks
        .values()
        .flat_map(|b| b.insts.iter().map(|i| i.ip() as u32))
        .collect();
    (func, addrs)
}

fn addr_of(f: &Function, mnemonic: iced_x86::Mnemonic, nth: usize) -> u32 {
    f.blocks
        .values()
        .flat_map(|b| b.insts.iter())
        .filter(|i| i.mnemonic() == mnemonic)
        .nth(nth)
        .unwrap()
        .ip() as u32
}

#[test]
fn dead_flags_removed() {
    let (f, addrs) = build(vec![], |a| {
        a.add(eax, 1).unwrap();
        a.add(eax, 2).unwrap();
        a.ret().unwrap();
    });
    let l = analyze(&f, false);
    // No status flag is live; DF is always live at ret (ABI ruling).
    assert_eq!(l.live_after(addrs[0]), Flags::DF);
    assert_eq!(l.live_after(addrs[1]), Flags::DF);
    assert!(!l.live_after(addrs[0]).intersects(Flags::ALL_STATUS));
}

#[test]
fn cmp_then_fallthrough_label_then_jcc() {
    let (f, _) = build(vec![], |a| {
        let mut b = a.create_label();
        let mut c = a.create_label();
        a.test(ecx, ecx).unwrap();
        a.jnz(c).unwrap();
        a.cmp(eax, ebx).unwrap();
        a.set_label(&mut b).unwrap();
        a.jz(c).unwrap();
        a.ret().unwrap();
        a.set_label(&mut c).unwrap();
        a.inc(eax).unwrap();
        a.jmp(b).unwrap();
    });
    let l = analyze(&f, false);
    let cmp = addr_of(&f, iced_x86::Mnemonic::Cmp, 0);
    assert!(l.live_after(cmp).contains(Flags::ZF));
}

#[test]
fn loop_carried_carry() {
    let (f, _) = build(vec![], |a| {
        let mut top = a.create_label();
        a.xor(edx, edx).unwrap();
        a.set_label(&mut top).unwrap();
        a.adc(eax, edx).unwrap();
        a.lea(ecx, ptr(ecx + 1)).unwrap();
        a.cmp(ecx, 10).unwrap();
        a.jb(top).unwrap();
        a.ret().unwrap();
    });
    let l = analyze(&f, false);
    // The cmp's CF is what jb reads; adc reads the CF left by the *previous*
    // iteration's cmp, so CF is live across the back edge into adc.
    let jb = addr_of(&f, iced_x86::Mnemonic::Jb, 0);
    assert!(l.live_after(jb).contains(Flags::CF));
    // CF live before adc means live after the xor and after jb.
    let xor = addr_of(&f, iced_x86::Mnemonic::Xor, 0);
    assert!(l.live_after(xor).contains(Flags::CF));
}

#[test]
fn pushfd_reads_all() {
    let (f, addrs) = build(vec![], |a| {
        a.add(eax, 1).unwrap();
        a.pushfd().unwrap();
        a.ret().unwrap();
    });
    let l = analyze(&f, false);
    assert!(l.live_after(addrs[0]).contains(Flags::ALL_STATUS));
}

#[test]
fn live_out_profile_flag() {
    let (f, addrs) = build(vec![], |a| {
        a.stc().unwrap();
        a.ret().unwrap();
    });
    assert!(analyze(&f, true).live_after(addrs[0]).contains(Flags::CF));
    assert!(!analyze(&f, false).live_after(addrs[0]).contains(Flags::CF));
}

#[test]
fn df_live_after_cld_at_ret() {
    let (f, _) = build(vec![], |a| {
        a.std().unwrap();
        a.rep().movsb().unwrap();
        a.cld().unwrap();
        a.ret().unwrap();
    });
    let l = analyze(&f, false);
    let cld = addr_of(&f, iced_x86::Mnemonic::Cld, 0);
    let std = addr_of(&f, iced_x86::Mnemonic::Std, 0);
    assert!(l.live_after(cld).contains(Flags::DF));
    // movsb reads DF, so std's DF is live too.
    assert!(l.live_after(std).contains(Flags::DF));
}

#[test]
fn call_kills_status_flags() {
    let (f, _) = build(vec![], |a| {
        let mut callee = a.create_label();
        let mut l = a.create_label();
        a.cmp(eax, ebx).unwrap();
        a.call(callee).unwrap();
        a.jz(l).unwrap();
        a.set_label(&mut l).unwrap();
        a.ret().unwrap();
        a.set_label(&mut callee).unwrap();
        a.ret().unwrap();
    });
    let l = analyze(&f, false);
    let cmp = addr_of(&f, iced_x86::Mnemonic::Cmp, 0);
    assert!(!l.live_after(cmp).contains(Flags::ZF));
    assert!(l.live_after(cmp).contains(Flags::DF), "call reads DF");
}

#[test]
fn halt_kills_all() {
    let (f, addrs) = build(vec![], |a| {
        a.stc().unwrap();
        a.hlt().unwrap();
    });
    let l = analyze(&f, true);
    assert_eq!(l.live_after(addrs[0]), Flags::NONE);
}

#[test]
fn switch_successors_union() {
    // jmp [table + eax*4] with three targets; only the second reads ZF.
    let mut table = Vec::new();
    let mut a = CodeAssembler::new(32).unwrap();
    let mut t0 = a.create_label();
    let mut t1 = a.create_label();
    let mut t2 = a.create_label();
    a.cmp(ecx, edx).unwrap();
    a.mov(eax, dword_ptr(DATA)).unwrap();
    a.cmp(eax, 3).unwrap();
    a.jae(t0).unwrap();
    a.jmp(dword_ptr(DATA + eax * 4)).unwrap();
    a.set_label(&mut t0).unwrap();
    a.ret().unwrap();
    a.set_label(&mut t1).unwrap();
    a.sete(al).unwrap();
    a.ret().unwrap();
    a.set_label(&mut t2).unwrap();
    a.ret().unwrap();
    let r = a
        .assemble_options(
            CODE as u64,
            iced_x86::BlockEncoderOptions::RETURN_NEW_INSTRUCTION_OFFSETS,
        )
        .unwrap();
    for l in [&t0, &t1, &t2] {
        table.extend((r.label_ip(l).unwrap() as u32).to_le_bytes());
    }
    let img = TestImage {
        code: vec![(CODE, r.inner.code_buffer)],
        data: vec![(DATA, table)],
        entry: CODE,
    };
    let p = discover(&img, &[], &[]);
    let f = p.functions.get(&CODE).unwrap();
    assert!(
        f.blocks
            .values()
            .any(|b| matches!(b.term, xrecomp::discover::Terminator::Switch { .. })),
        "test needs a Switch terminator"
    );
    let l = analyze(f, false);
    // The `cmp eax,3` / jae precede the switch and clobber ZF, so test the
    // switch block head itself: live_after(jae) is the live-in of the switch
    // block, which must include ZF through target t1's sete.
    let jae = addr_of(f, iced_x86::Mnemonic::Jae, 0);
    assert!(l.live_after(jae).contains(Flags::ZF));
}
