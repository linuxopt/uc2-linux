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

/// `cmp eax,ebx; <mid>; jz L; L: ret` -> is ZF live after the cmp?
fn zf_live_after_cmp_with(mid: impl FnOnce(&mut CodeAssembler)) -> bool {
    let (f, _) = build(vec![], |a| {
        let mut l = a.create_label();
        a.cmp(eax, ebx).unwrap();
        mid(a);
        a.jz(l).unwrap();
        a.set_label(&mut l).unwrap();
        a.ret().unwrap();
    });
    let cmp = addr_of(&f, iced_x86::Mnemonic::Cmp, 0);
    analyze(&f, false).live_after(cmp).contains(Flags::ZF)
}

#[test]
fn shift_by_cl_keeps_prior_flags_live() {
    assert!(zf_live_after_cmp_with(|a| a.shl(edx, cl).unwrap()));
    assert!(zf_live_after_cmp_with(|a| a.rcr(edx, cl).unwrap()));
}

#[test]
fn shift_by_imm_zero_keeps_flags() {
    assert!(zf_live_after_cmp_with(|a| a.shl(edx, 0).unwrap()));
    assert!(zf_live_after_cmp_with(|a| a.shr(edx, 32).unwrap()));
    assert!(zf_live_after_cmp_with(|a| a.shl(dl, 32).unwrap()));
}

#[test]
fn shift_by_imm_kills() {
    assert!(!zf_live_after_cmp_with(|a| a.shl(edx, 3).unwrap()));
    assert!(!zf_live_after_cmp_with(|a| a.shl(edx, 1).unwrap()));
}

#[test]
fn shld_by_cl_keeps_flags() {
    assert!(zf_live_after_cmp_with(|a| a.shld(edx, ecx, cl).unwrap()));
    assert!(zf_live_after_cmp_with(|a| a.shrd(edx, ecx, 0).unwrap()));
    assert!(!zf_live_after_cmp_with(|a| a.shld(edx, ecx, 4).unwrap()));
}

#[test]
fn repe_cmpsb_keeps_flags() {
    assert!(zf_live_after_cmp_with(|a| a.repe().cmpsb().unwrap()));
    assert!(zf_live_after_cmp_with(|a| a.repne().scasb().unwrap()));
}

#[test]
fn cmpsb_without_rep_kills() {
    assert!(!zf_live_after_cmp_with(|a| a.cmpsb().unwrap()));
    assert!(!zf_live_after_cmp_with(|a| a.scasb().unwrap()));
}

#[test]
fn switch_successors_union() {
    // Table: [t0, t1, t2, t1] (t1 duplicated). t1 reads ZF, t2 reads CF.
    let mut a = CodeAssembler::new(32).unwrap();
    let mut t0 = a.create_label();
    let mut t1 = a.create_label();
    let mut t2 = a.create_label();
    a.cmp(ecx, edx).unwrap();
    a.mov(eax, dword_ptr(DATA + 0x100)).unwrap();
    a.test(eax, eax).unwrap();
    a.jmp(dword_ptr(DATA + eax * 4)).unwrap();
    a.set_label(&mut t0).unwrap();
    a.ret().unwrap();
    a.set_label(&mut t1).unwrap();
    a.sete(al).unwrap();
    a.ret().unwrap();
    a.set_label(&mut t2).unwrap();
    a.setb(al).unwrap();
    a.ret().unwrap();
    let r = a
        .assemble_options(
            CODE as u64,
            iced_x86::BlockEncoderOptions::RETURN_NEW_INSTRUCTION_OFFSETS,
        )
        .unwrap();
    let ip = |l: &CodeLabel| r.label_ip(l).unwrap() as u32;
    let table: Vec<u8> = [ip(&t0), ip(&t1), ip(&t2), ip(&t1)]
        .iter()
        .flat_map(|x| x.to_le_bytes())
        .collect();
    let img = TestImage {
        code: vec![(CODE, r.inner.code_buffer)],
        data: vec![(DATA, table)],
        entry: CODE,
    };
    let p = discover(&img, &[], &[]);
    let f = p.functions.get(&CODE).unwrap();
    let sw = f
        .blocks
        .values()
        .find_map(|b| match &b.term {
            xrecomp::discover::Terminator::Switch { targets, .. } => Some(targets.clone()),
            _ => None,
        })
        .expect("test needs a Switch terminator");
    assert!(sw.len() >= 3 && sw.iter().filter(|&&t| t == sw[1]).count() >= 2);
    let l = analyze(f, false);
    // `jmp [..]` touches no flags, so live_after(test) is the union over
    // the switch targets.
    let test = addr_of(f, iced_x86::Mnemonic::Test, 0);
    let live = l.live_after(test);
    assert!(live.contains(Flags::ZF), "{live:?}");
    assert!(live.contains(Flags::CF), "{live:?}");
}

/// rcl/rcr read CF in every form, even when iced reports no flag use for a
/// count that rotates by 0 (`rcl dl, 9`: OF is set from CF), R26.
#[test]
fn rcl_always_reads_cf() {
    use iced_x86::Mnemonic::{Add, Rcl, Rcr};
    let (f, _) = build(vec![], |a| {
        a.add(al, bl).unwrap();
        a.rcl(dl, 9).unwrap();
        a.add(ecx, 1).unwrap();
        a.rcr(ax, 17).unwrap();
        a.ret().unwrap();
    });
    let l = analyze(&f, false);
    assert!(l.live_after(addr_of(&f, Add, 0)).contains(Flags::CF));
    assert!(l.live_after(addr_of(&f, Add, 1)).contains(Flags::CF));
    // Nothing after the rotates reads CF.
    assert!(!l.live_after(addr_of(&f, Rcl, 0)).contains(Flags::CF));
    assert!(!l.live_after(addr_of(&f, Rcr, 0)).contains(Flags::CF));
}

/// Tail calls use the target's entry live-in from the program-wide fixed
/// point (R55):
///   entry: call G1; call G2; call G4; call G3; cmp eax,ebx; jmp G4
///   G1: jne L; inc eax; L: ret        (ZF live on entry)
///   G2: cmp eax,ebx; jmp G3           (G3 reads no flag: cmp is dead)
///   G3: ret
///   G4: jmp G1                        (ZF live through the tail call)
#[test]
fn tail_call_uses_target_entry_live_in() {
    use iced_x86::Mnemonic::Cmp;
    use xrecomp::liveness::{analyze_with, entry_live_ins};
    let mut a = CodeAssembler::new(32).unwrap();
    let mut g: Vec<CodeLabel> = (0..4).map(|_| a.create_label()).collect();
    let mut l = a.create_label();
    a.call(g[0]).unwrap();
    a.call(g[1]).unwrap();
    a.call(g[3]).unwrap();
    a.call(g[2]).unwrap();
    a.cmp(eax, ebx).unwrap();
    a.jmp(g[3]).unwrap();
    a.set_label(&mut g[0]).unwrap();
    a.jne(l).unwrap();
    a.inc(eax).unwrap();
    a.set_label(&mut l).unwrap();
    a.ret().unwrap();
    a.set_label(&mut g[1]).unwrap();
    a.cmp(eax, ebx).unwrap();
    a.jmp(g[2]).unwrap();
    a.set_label(&mut g[2]).unwrap();
    a.ret().unwrap();
    a.set_label(&mut g[3]).unwrap();
    a.jmp(g[0]).unwrap();
    let r = a
        .assemble_options(
            CODE as u64,
            iced_x86::BlockEncoderOptions::RETURN_NEW_INSTRUCTION_OFFSETS,
        )
        .unwrap();
    let ip: Vec<u32> = g.iter().map(|x| r.label_ip(x).unwrap() as u32).collect();
    let img = TestImage {
        code: vec![(CODE, r.inner.code_buffer)],
        data: vec![],
        entry: CODE,
    };
    let p = discover(&img, &[], &[]);
    assert_eq!(
        p.functions.keys().copied().collect::<Vec<_>>(),
        vec![CODE, ip[0], ip[1], ip[2], ip[3]]
    );
    let live = entry_live_ins(&p, &|_| false);
    assert!(live[&ip[0]].contains(Flags::ZF), "{:?}", live[&ip[0]]);
    assert!(live[&ip[3]].contains(Flags::ZF), "transitive through G4");
    assert!(!live[&ip[1]].intersects(Flags::ALL_STATUS));
    assert!(!live[&ip[2]].intersects(Flags::ALL_STATUS));
    assert!(!live[&CODE].intersects(Flags::ALL_STATUS));

    let get = |t: u32| live.get(&t).copied();
    let e = &p.functions[&CODE];
    let le = analyze_with(e, false, &get);
    assert!(le.live_after(addr_of(e, Cmp, 0)).contains(Flags::ZF));
    let g2 = &p.functions[&ip[1]];
    let l2 = analyze_with(g2, false, &get);
    assert!(
        !l2.live_after(addr_of(g2, Cmp, 0))
            .intersects(Flags::ALL_STATUS)
    );
    // Without the target's live-in a tail call keeps every flag.
    let l2 = analyze(g2, false);
    assert_eq!(l2.live_after(addr_of(g2, Cmp, 0)), Flags::ALL);
}
