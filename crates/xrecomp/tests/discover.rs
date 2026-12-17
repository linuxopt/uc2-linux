use iced_x86::BlockEncoderOptions;
use iced_x86::code_asm::*;
use sha1::{Digest, Sha1};
use std::process::Command;
use xrecomp::census::census;
use xrecomp::discover::{Program, Terminator, discover, discover_excluding};
use xrecomp::image::TestImage;

const CODE: u32 = 0x10000;
const DATA: u32 = 0x20000;

/// Assembles twice: the first pass (with placeholder addresses) finds every
/// returned label's address, the second pass gets those addresses in `addr`
/// so code can embed them in data or memory operands.
fn asm(f: impl Fn(&mut CodeAssembler, &[u32]) -> Vec<CodeLabel>) -> (Vec<u8>, Vec<u32>) {
    let pass = |addr: &[u32]| {
        let mut a = CodeAssembler::new(32).unwrap();
        let labels = f(&mut a, addr);
        let r = a
            .assemble_options(
                CODE as u64,
                BlockEncoderOptions::RETURN_NEW_INSTRUCTION_OFFSETS,
            )
            .unwrap();
        let ips: Vec<u32> = labels
            .iter()
            .map(|l| r.label_ip(l).unwrap() as u32)
            .collect();
        (r.inner.code_buffer, ips)
    };
    let (_, ips) = pass(&[0x1000_0000; 32]);
    let (code, ips2) = pass(&ips);
    assert_eq!(ips, ips2, "layout changed between passes");
    (code, ips)
}

fn img(code: Vec<u8>, data: Vec<u8>) -> TestImage {
    TestImage {
        code: vec![(CODE, code)],
        data: if data.is_empty() {
            vec![]
        } else {
            vec![(DATA, data)]
        },
        entry: CODE,
    }
}

fn dwords(v: &[u32]) -> Vec<u8> {
    v.iter().flat_map(|x| x.to_le_bytes()).collect()
}

fn block_starts(p: &Program) -> Vec<u32> {
    p.functions
        .values()
        .flat_map(|f| f.blocks.keys().copied())
        .collect()
}

#[test]
fn finds_call_targets_and_tail_calls() {
    // entry: call F1; jmp F2.   F1: call F2; ret.   F2: ret.
    // F2 is a seed because F1 calls it, so entry's jmp to it is a tail call.
    let (code, l) = asm(|a, _| {
        let mut f1 = a.create_label();
        let mut f2 = a.create_label();
        a.call(f1).unwrap();
        a.jmp(f2).unwrap();
        a.set_label(&mut f1).unwrap();
        a.call(f2).unwrap();
        a.ret().unwrap();
        a.set_label(&mut f2).unwrap();
        a.ret().unwrap();
        vec![f1, f2]
    });
    let p = discover(&img(code, vec![]), &[], &[]);
    assert_eq!(
        p.functions.keys().copied().collect::<Vec<_>>(),
        vec![CODE, l[0], l[1]]
    );
    let e = &p.functions[&CODE];
    assert_eq!(e.blocks.len(), 1);
    let b = e.blocks.values().last().unwrap();
    assert_eq!(b.term, Terminator::TailCall(l[1]));
    assert_eq!(b.insts.len(), 2, "call does not end a block");
    assert_eq!(
        p.functions[&l[0]].blocks[&l[0]].term,
        Terminator::Ret { pop: 0 }
    );
    assert!(p.bad_decodes.is_empty());
    assert_eq!(p.rejected_seeds, 0);
}

#[test]
fn fallthrough_into_next_function_is_tail_call() {
    // entry: call F; (falls straight into F)   F: ret
    let (code, l) = asm(|a, _| {
        let mut f = a.create_label();
        a.call(f).unwrap();
        a.set_label(&mut f).unwrap();
        a.ret().unwrap();
        vec![f]
    });
    let p = discover(&img(code, vec![]), &[], &[]);
    let e = &p.functions[&CODE];
    assert_eq!(e.blocks.len(), 1);
    assert_eq!(e.blocks[&CODE].term, Terminator::TailCall(l[0]));
    assert!(p.functions.contains_key(&l[0]));
}

#[test]
fn jump_table_with_bound() {
    let (code, l) = asm(|a, x| {
        let mut def = a.create_label();
        let mut table = a.create_label();
        let mut c: Vec<CodeLabel> = (0..4).map(|_| a.create_label()).collect();
        a.cmp(eax, 3).unwrap();
        a.ja(def).unwrap();
        a.jmp(dword_ptr(eax * 4 + x[0])).unwrap();
        a.set_label(&mut table).unwrap();
        a.dd(&[x[1], x[2], x[3], x[4]]).unwrap();
        for (i, lab) in c.iter_mut().enumerate() {
            a.set_label(lab).unwrap();
            a.mov(eax, i as u32 + 10).unwrap();
            a.ret().unwrap();
        }
        a.set_label(&mut def).unwrap();
        a.xor(eax, eax).unwrap();
        a.ret().unwrap();
        let mut v = vec![table];
        v.extend(c);
        v.push(def);
        v
    });
    let (table, cases, def) = (l[0], l[1..5].to_vec(), l[5]);
    let p = discover(&img(code, vec![]), &[], &[]);
    assert!(p.bad_decodes.is_empty(), "{:x?}", p.bad_decodes);
    let f = &p.functions[&CODE];
    let switches: Vec<_> = f
        .blocks
        .values()
        .filter_map(|b| match &b.term {
            Terminator::Switch { table, targets } => Some((*table, targets.clone())),
            _ => None,
        })
        .collect();
    assert_eq!(switches, vec![(table, cases.clone())]);
    let starts = block_starts(&p);
    assert!(
        !starts.iter().any(|&s| (table..table + 16).contains(&s)),
        "block inside table: {starts:x?}"
    );
    for c in cases.iter().chain([&def]) {
        assert!(f.blocks.contains_key(c), "missing block {c:x}");
    }
    // cmp; ja -> Branch whose taken edge is the default.
    assert_eq!(
        f.blocks[&CODE].term,
        Terminator::Branch {
            taken: def,
            not_taken: f.blocks.keys().nth(1).copied().unwrap()
        }
    );
    // The table bytes never appear as decoded instructions.
    for b in f.blocks.values() {
        for i in &b.insts {
            let ip = i.ip32();
            assert!(ip + i.len() as u32 <= table || ip >= table + 16);
        }
    }
}

#[test]
fn byte_indexed_jump_table() {
    // MSVC two-level switch: cmp ecx,5; ja def; movzx eax, byte [ecx+BT]; jmp [eax*4+T]
    let bytes = [0u8, 1, 0, 2, 2, 1];
    let (code, l) = asm(|a, x| {
        let mut def = a.create_label();
        let mut table = a.create_label();
        let mut btable = a.create_label();
        let mut c: Vec<CodeLabel> = (0..3).map(|_| a.create_label()).collect();
        a.cmp(ecx, 5).unwrap();
        a.ja(def).unwrap();
        a.movzx(eax, byte_ptr(ecx + x[1])).unwrap();
        a.jmp(dword_ptr(eax * 4 + x[0])).unwrap();
        a.set_label(&mut table).unwrap();
        a.dd(&[x[2], x[3], x[4]]).unwrap();
        a.set_label(&mut btable).unwrap();
        a.db(&bytes).unwrap();
        a.int3().unwrap();
        a.int3().unwrap();
        for (i, lab) in c.iter_mut().enumerate() {
            a.set_label(lab).unwrap();
            a.mov(eax, i as u32 + 10).unwrap();
            a.ret().unwrap();
        }
        a.set_label(&mut def).unwrap();
        a.xor(eax, eax).unwrap();
        a.ret().unwrap();
        let mut v = vec![table, btable];
        v.extend(c);
        v.push(def);
        v
    });
    let (table, btable, cases) = (l[0], l[1], l[2..5].to_vec());
    let p = discover(&img(code, vec![]), &[], &[]);
    assert!(p.bad_decodes.is_empty(), "{:x?}", p.bad_decodes);
    let f = &p.functions[&CODE];
    let sw: Vec<_> = f
        .blocks
        .values()
        .filter_map(|b| match &b.term {
            Terminator::Switch { table, targets } => Some((*table, targets.clone())),
            _ => None,
        })
        .collect();
    assert_eq!(sw, vec![(table, cases.clone())]);
    let starts = block_starts(&p);
    assert!(
        !starts
            .iter()
            .any(|&s| (table..btable + bytes.len() as u32).contains(&s)),
        "block inside tables: {starts:x?}"
    );
}

#[test]
fn jump_table_without_bound_reads_code_pointers() {
    // No cmp/ja: read entries while they point into code.
    let (code, l) = asm(|a, _| {
        let mut c: Vec<CodeLabel> = (0..3).map(|_| a.create_label()).collect();
        a.mov(eax, dword_ptr(esp + 4)).unwrap();
        a.jmp(dword_ptr(eax * 4 + DATA)).unwrap();
        for (i, lab) in c.iter_mut().enumerate() {
            a.set_label(lab).unwrap();
            a.mov(eax, i as u32).unwrap();
            a.ret().unwrap();
        }
        c
    });
    let data = dwords(&[l[0], l[1], l[2], 0, l[0]]);
    let p = discover(&img(code, data), &[], &[]);
    let f = &p.functions[&CODE];
    assert_eq!(
        f.blocks[&CODE].term,
        Terminator::Switch {
            table: DATA,
            targets: l.clone()
        }
    );
}

/// `cmp eax, 3` … `ja def` … `jmp [eax*4+DATA]` with `between_cmp_ja` and
/// `between_ja_jmp` emitted in the gaps; the data table holds 6 code
/// pointers so a missed bound (fallback) is visible as 6 targets.
fn scheduled_switch(
    between_cmp_ja: impl Fn(&mut CodeAssembler),
    between_ja_jmp: impl Fn(&mut CodeAssembler),
) -> Vec<u32> {
    let (code, l) = asm(|a, _| {
        let mut def = a.create_label();
        let mut c: Vec<CodeLabel> = (0..4).map(|_| a.create_label()).collect();
        a.cmp(eax, 3).unwrap();
        between_cmp_ja(a);
        a.ja(def).unwrap();
        between_ja_jmp(a);
        a.jmp(dword_ptr(eax * 4 + DATA)).unwrap();
        for (i, lab) in c.iter_mut().enumerate() {
            a.set_label(lab).unwrap();
            a.mov(eax, i as u32).unwrap();
            a.ret().unwrap();
        }
        a.set_label(&mut def).unwrap();
        a.ret().unwrap();
        c
    });
    let data = dwords(&[l[0], l[1], l[2], l[3], l[0], l[1], 0]);
    let p = discover(&img(code, data), &[], &[]);
    p.functions[&CODE]
        .blocks
        .values()
        .find_map(|b| match &b.term {
            Terminator::Switch { targets, .. } => Some(targets.clone()),
            _ => None,
        })
        .unwrap()
}

#[test]
fn jump_table_bound_skips_scheduled_instructions() {
    // MSVC interleaves spills and x87 code; none writes eax, CF or ZF.
    let t = scheduled_switch(
        |a| {
            a.mov(dword_ptr(esp + 0x20), edi).unwrap();
            a.fld(dword_ptr(ecx + 4)).unwrap();
            a.fstp(dword_ptr(esp + 0x1c)).unwrap();
            a.push(ebp).unwrap();
            a.mov(ecx, 0x10u32).unwrap();
        },
        |a| {
            a.mov(edx, dword_ptr(esp + 8)).unwrap();
        },
    );
    assert_eq!(t.len(), 4);
    // An instruction that writes the index register (or flags) breaks the
    // pattern: no bound, so entries are read while they point into code.
    let t = scheduled_switch(|_| {}, |a| a.mov(eax, dword_ptr(esp + 4)).unwrap());
    assert_eq!(t.len(), 6);
    let t = scheduled_switch(|a| a.add(ecx, 1).unwrap(), |_| {});
    assert_eq!(t.len(), 6);
}

/// `<load edi>` `cmp eax, edi` `ja def` `jmp [eax*4+DATA]`; the data table
/// holds 6 code pointers, so a missed bound shows as 6 targets.
fn register_bound_switch(load: impl Fn(&mut CodeAssembler)) -> Vec<u32> {
    let (code, l) = asm(|a, _| {
        let mut def = a.create_label();
        let mut c: Vec<CodeLabel> = (0..4).map(|_| a.create_label()).collect();
        load(a);
        a.cmp(eax, edi).unwrap();
        a.ja(def).unwrap();
        a.jmp(dword_ptr(eax * 4 + DATA)).unwrap();
        for (i, lab) in c.iter_mut().enumerate() {
            a.set_label(lab).unwrap();
            a.mov(eax, i as u32).unwrap();
            a.ret().unwrap();
        }
        a.set_label(&mut def).unwrap();
        a.ret().unwrap();
        c
    });
    let data = dwords(&[l[0], l[1], l[2], l[3], l[0], l[1], 0]);
    let p = discover(&img(code, data), &[], &[]);
    p.functions[&CODE]
        .blocks
        .values()
        .find_map(|b| match &b.term {
            Terminator::Switch { targets, .. } => Some(targets.clone()),
            _ => None,
        })
        .unwrap()
}

#[test]
fn jump_table_bound_in_a_register_holding_a_constant() {
    // XONLINE's 0x348c2e: `push 9; pop edi; cmp eax, edi; ja`.
    let t = register_bound_switch(|a| {
        a.push(3).unwrap();
        a.pop(edi).unwrap();
    });
    assert_eq!(t.len(), 4);
    let t = register_bound_switch(|a| {
        a.mov(edi, 3u32).unwrap();
        a.mov(esi, ecx).unwrap(); // leaves edi alone
    });
    assert_eq!(t.len(), 4);
    // edi not a known constant: no bound, entries read while they point into code.
    let t = register_bound_switch(|a| a.mov(edi, dword_ptr(esp + 4)).unwrap());
    assert_eq!(t.len(), 6);
}

#[test]
fn seed_inside_later_found_table_is_rejected() {
    // F (switch with an in-code table) is reached only through G, a
    // vtable seed above it; the vtable's other pointer X lies inside F's
    // table and sorts before G, so it is tried before the table is known.
    let (code, l) = asm(|a, x| {
        let mut f = a.create_label();
        let mut g = a.create_label();
        let mut def = a.create_label();
        let mut table = a.create_label();
        let mut c: Vec<CodeLabel> = (0..2).map(|_| a.create_label()).collect();
        a.ret().unwrap();
        a.set_label(&mut f).unwrap();
        a.cmp(eax, 1).unwrap();
        a.ja(def).unwrap();
        a.jmp(dword_ptr(eax * 4 + x[1])).unwrap();
        a.set_label(&mut table).unwrap();
        a.dd(&[x[3], x[4]]).unwrap();
        for lab in c.iter_mut() {
            a.set_label(lab).unwrap();
            a.nop().unwrap();
            a.nop().unwrap();
        }
        a.set_label(&mut def).unwrap();
        a.ret().unwrap();
        a.int3().unwrap();
        a.set_label(&mut g).unwrap();
        a.call(f).unwrap();
        a.ret().unwrap();
        let mut v = vec![f, table, g];
        v.extend(c);
        v
    });
    let (f, table, g) = (l[0], l[1], l[2]);
    // Table bytes [c0 00 01 00 c1 00 01 00]: from table+1 they decode as
    // `add [ecx],al; add al,al; add [ecx],al; add ...` into the case code.
    let x = table + 1;
    let p = discover(&img(code, dwords(&[x, g])), &[], &[]);
    assert!(p.functions.contains_key(&f) && p.functions.contains_key(&g));
    assert!(!p.functions.contains_key(&x), "{:x?}", p.functions.keys());
    assert_eq!(p.rejected_seeds, 1);
    assert!(p.bad_decodes.is_empty());
}

#[test]
fn other_indirect_jump() {
    let (code, _) = asm(|a, _| {
        a.jmp(eax).unwrap();
        vec![]
    });
    let p = discover(&img(code, vec![]), &[], &[]);
    assert_eq!(
        p.functions[&CODE].blocks[&CODE].term,
        Terminator::IndirectJump
    );
}

#[test]
fn far_jump_continues_at_its_offset() {
    // entry: sti; jmp far 8:NEXT (CS reload); NEXT: mov eax, ecx; ret 8
    let (code, l) = asm(|a, x| {
        let mut next = a.create_label();
        a.sti().unwrap();
        let mut far = vec![0xEA];
        far.extend(x[0].to_le_bytes());
        far.extend([0x08, 0x00]);
        a.db(&far).unwrap();
        a.set_label(&mut next).unwrap();
        a.mov(eax, ecx).unwrap();
        a.ret_1(8).unwrap();
        vec![next]
    });
    let p = discover(&img(code, vec![]), &[], &[]);
    let f = &p.functions[&CODE];
    assert_eq!(f.blocks[&CODE].term, Terminator::Jump(l[0]));
    assert_eq!(f.blocks[&l[0]].term, Terminator::Ret { pop: 8 });
    assert_eq!(function_starts(&p), vec![CODE]);
}

#[test]
fn vtable_in_data_seeds_functions() {
    let (code, l) = asm(|a, _| {
        let mut f: Vec<CodeLabel> = (0..4).map(|_| a.create_label()).collect();
        a.ret().unwrap();
        for (i, lab) in f.iter_mut().enumerate() {
            a.set_label(lab).unwrap();
            a.mov(eax, i as u32).unwrap();
            a.ret().unwrap();
        }
        f
    });
    // Three consecutive code pointers, then a lone one: each target follows
    // a ret, so the lone one is a seed too (R65).
    let data = dwords(&[l[0], l[1], l[2], 0, l[3], 0]);
    let p = discover(&img(code, data), &[], &[]);
    assert_eq!(
        p.functions.keys().copied().collect::<Vec<_>>(),
        vec![CODE, l[0], l[1], l[2], l[3]]
    );
    assert_eq!(p.rejected_seeds, 0);
}

#[test]
fn code_pointer_in_non_code_bytes_seeds_function() {
    // entry: ret | int3 x3 | dd F (never decoded) | int3 | F: mov eax,1; ret
    // The pointer sits in a code range, in bytes no instruction covers (R65).
    let (code, l) = asm(|a, x| {
        let mut f = a.create_label();
        a.ret().unwrap();
        a.db(&[0xCC; 3]).unwrap();
        a.dd(&[x[0]]).unwrap();
        a.int3().unwrap();
        a.set_label(&mut f).unwrap();
        a.mov(eax, 1u32).unwrap();
        a.ret().unwrap();
        vec![f]
    });
    assert_eq!(l[0], CODE + 9, "layout: the pointer is at CODE + 4");
    let p = discover(&img(code, vec![]), &[], &[]);
    assert_eq!(function_starts(&p), vec![CODE, l[0]]);
    assert_eq!(p.rejected_seeds, 0);
}

#[test]
fn code_pointer_inside_decoded_code_is_not_a_seed() {
    // Layout (each `add eax, imm32` is 05 + an aligned imm32 naming H1/H2):
    //   CODE:  nop x3; add eax, H1; ret | int3 x3 |
    //   G:     nop x3; add eax, H2; ret | int3 |
    //   H1:    mov eax,1; ret | int3 | H2: mov eax,2; ret
    // G is seeded by a lone data pointer. Both immediates are aligned code
    // pointers in a code range, but their bytes are decoded code: H1's lies
    // in definite code, H2's in G, accepted speculatively, so H2 is only
    // dropped by the closure's recheck (R65). Neither H is a function.
    let (code, l) = asm(|a, x| {
        let mut g = a.create_label();
        let mut h1 = a.create_label();
        let mut h2 = a.create_label();
        a.db(&[0x90, 0x90, 0x90, 0x05]).unwrap();
        a.dd(&[x[1]]).unwrap();
        a.ret().unwrap();
        a.db(&[0xCC; 3]).unwrap();
        a.set_label(&mut g).unwrap();
        a.db(&[0x90, 0x90, 0x90, 0x05]).unwrap();
        a.dd(&[x[2]]).unwrap();
        a.ret().unwrap();
        a.int3().unwrap();
        a.set_label(&mut h1).unwrap();
        a.mov(eax, 1u32).unwrap();
        a.ret().unwrap();
        a.int3().unwrap();
        a.set_label(&mut h2).unwrap();
        a.mov(eax, 2u32).unwrap();
        a.ret().unwrap();
        vec![g, h1, h2]
    });
    assert_eq!(l[0], CODE + 12, "layout: both immediates are aligned");
    let p = discover(&img(code, dwords(&[0, l[0], 0])), &[], &[]);
    assert_eq!(function_starts(&p), vec![CODE, l[0]]);
    assert_eq!(p.rejected_seeds, 0);
}

#[test]
fn lone_pointer_needs_a_strict_boundary() {
    // entry: call M; ret | int3 |
    // W0: xor eax,eax; jmp W0 |
    // W:  mov eax,1; jmp W |                      (after a jmp)
    // P:  push ebp; mov ebp,esp (55 8B EC); pop ebp; ret | (after a jmp)
    // M:  cmp eax,ebx (3B C3) | N: inc eax; ret   (after a C3 byte, but splits M)
    let (code, l) = asm(|a, _| {
        let mut w0 = a.create_label();
        let mut w = a.create_label();
        let mut pr = a.create_label();
        let mut m = a.create_label();
        let mut n = a.create_label();
        a.call(m).unwrap();
        a.ret().unwrap();
        a.int3().unwrap();
        a.set_label(&mut w0).unwrap();
        a.xor(eax, eax).unwrap();
        a.jmp(w0).unwrap();
        a.set_label(&mut w).unwrap();
        a.mov(eax, 1u32).unwrap();
        a.jmp(w).unwrap();
        a.set_label(&mut pr).unwrap();
        a.db(&[0x55, 0x8B, 0xEC]).unwrap(); // push ebp; mov ebp, esp
        a.pop(ebp).unwrap();
        a.ret().unwrap();
        a.set_label(&mut m).unwrap();
        a.db(&[0x3B, 0xC3]).unwrap();
        a.set_label(&mut n).unwrap();
        a.inc(eax).unwrap();
        a.ret().unwrap();
        vec![w, pr, m, n]
    });
    let [w, pr, m, n] = l[..] else { unreachable!() };
    // Lone pointers: after a jmp only P (frame prologue) is a seed; N would
    // split M's code at the fall-through of `cmp`.
    let p = discover(&img(code.clone(), dwords(&[w, 0, pr, 0, n])), &[], &[]);
    assert_eq!(function_starts(&p), vec![CODE, pr, m]);
    assert_eq!(p.rejected_seeds, 2);
    // In a run, W keeps the weaker boundary test; N is still rejected.
    let p = discover(&img(code, dwords(&[w, pr, 0, n])), &[], &[]);
    assert_eq!(function_starts(&p), vec![CODE, w, pr, m]);
    assert_eq!(p.rejected_seeds, 1);
}

#[test]
fn excluded_speculative_seeds_are_rejected() {
    // entry: call F; ret.  F: ret.  A, B: mov eax, k; ret (vtable seeds).
    let (code, l) = asm(|a, _| {
        let mut f: Vec<CodeLabel> = (0..3).map(|_| a.create_label()).collect();
        a.call(f[0]).unwrap();
        a.ret().unwrap();
        for (i, lab) in f.iter_mut().enumerate() {
            a.set_label(lab).unwrap();
            a.mov(eax, i as u32).unwrap();
            a.ret().unwrap();
        }
        f
    });
    let data = dwords(&[l[1], l[2], 0]);
    let image = img(code, data);
    let all = discover(&image, &[], &[]);
    assert_eq!(function_starts(&all), vec![CODE, l[0], l[1], l[2]]);
    assert_eq!(all.rejected_seeds, 0);
    // Excluding a seed rejects it; definite entries (the image entry, a
    // direct call target) are never excluded.
    let p = discover_excluding(&image, &[], &[], &[l[1], CODE, l[0]]);
    assert_eq!(function_starts(&p), vec![CODE, l[0], l[2]]);
    assert_eq!(p.rejected_seeds, 1);
}

#[test]
fn code_pointer_immediates_seed_functions() {
    let (code, l) = asm(|a, x| {
        let mut f: Vec<CodeLabel> = (0..3).map(|_| a.create_label()).collect();
        let mut junk = a.create_label();
        a.push(x[0]).unwrap();
        a.mov(ecx, x[1]).unwrap();
        a.mov(dword_ptr(DATA), x[2]).unwrap();
        a.push(x[3]).unwrap();
        a.ret().unwrap();
        for (i, lab) in f.iter_mut().enumerate() {
            a.set_label(lab).unwrap();
            a.mov(eax, i as u32).unwrap();
            a.ret().unwrap();
        }
        // Not code: FF /7 is an invalid opcode.
        a.set_label(&mut junk).unwrap();
        a.db(&[0xFF, 0xFF, 0xFF, 0xFF]).unwrap();
        f.push(junk);
        f
    });
    let p = discover(&img(code, vec![0; 16]), &[], &[]);
    assert_eq!(
        p.functions.keys().copied().collect::<Vec<_>>(),
        vec![CODE, l[0], l[1], l[2]]
    );
    assert_eq!(p.rejected_seeds, 1, "junk pointer rejected");
    assert!(p.bad_decodes.is_empty(), "speculative code never records");
}

#[test]
fn speculative_seed_rejected_when_leaving_code() {
    // A pushed pointer whose code runs off the end of the code range.
    let (mut code, l) = asm(|a, x| {
        let mut f = a.create_label();
        a.push(x[0]).unwrap();
        a.ret().unwrap();
        a.set_label(&mut f).unwrap();
        a.nop().unwrap();
        vec![f]
    });
    code.push(0x90);
    let p = discover(&img(code, vec![]), &[], &[]);
    assert_eq!(p.functions.keys().copied().collect::<Vec<_>>(), vec![CODE]);
    assert_eq!(p.rejected_seeds, 1);
    let _ = l;
}

#[test]
fn jump_into_other_function_body() {
    // entry: call F2; jmp MID.   F2: mov eax,1; MID: mov ebx,2; ret
    let (code, l) = asm(|a, _| {
        let mut f2 = a.create_label();
        let mut mid = a.create_label();
        a.call(f2).unwrap();
        a.jmp(mid).unwrap();
        a.set_label(&mut f2).unwrap();
        a.mov(eax, 1u32).unwrap();
        a.set_label(&mut mid).unwrap();
        a.mov(ebx, 2u32).unwrap();
        a.ret().unwrap();
        vec![f2, mid]
    });
    let (f2, mid) = (l[0], l[1]);
    let p = discover(&img(code, vec![]), &[], &[]);
    let e = &p.functions[&CODE];
    assert_eq!(e.blocks[&CODE].term, Terminator::Jump(mid));
    assert_eq!(e.blocks[&mid].term, Terminator::Ret { pop: 0 });
    let g = &p.functions[&f2];
    assert_eq!(g.blocks.keys().copied().collect::<Vec<_>>(), vec![f2]);
    assert_eq!(g.blocks[&f2].insts.len(), 3);
    assert_eq!(p.functions.len(), 2);
}

#[test]
fn invalid_opcode_halts() {
    let (code, l) = asm(|a, _| {
        let mut bad = a.create_label();
        a.test(eax, eax).unwrap();
        a.jne(bad).unwrap();
        a.ret().unwrap();
        a.set_label(&mut bad).unwrap();
        a.inc(eax).unwrap();
        a.db(&[0xFF, 0xFF, 0x12, 0x34]).unwrap();
        vec![bad]
    });
    let bad = l[0];
    let p = discover(&img(code, vec![]), &[], &[]);
    let f = &p.functions[&CODE];
    assert_eq!(f.blocks[&bad].term, Terminator::Halt);
    assert_eq!(f.blocks[&bad].insts.len(), 1);
    assert_eq!(p.bad_decodes, vec![bad + 1]);
}

#[test]
fn halts_ret_pop_and_padding() {
    // entry: test; je A; ret 8; int3 int3; A: ud2   ; hlt-only hint function
    let (code, l) = asm(|a, _| {
        let mut ud = a.create_label();
        let mut h = a.create_label();
        a.test(eax, eax).unwrap();
        a.je(ud).unwrap();
        a.ret_1(8).unwrap();
        a.int3().unwrap();
        a.int3().unwrap();
        a.set_label(&mut ud).unwrap();
        a.ud2().unwrap();
        a.set_label(&mut h).unwrap();
        a.hlt().unwrap();
        a.int3().unwrap();
        vec![ud, h]
    });
    let p = discover(&img(code, vec![]), &[], &[l[1]]);
    let f = &p.functions[&CODE];
    assert_eq!(f.blocks.len(), 3);
    let ret = f.blocks.values().nth(1).unwrap();
    assert_eq!(ret.term, Terminator::Ret { pop: 8 });
    assert_eq!(ret.insts.len(), 1, "int3 padding is not decoded");
    assert_eq!(f.blocks[&l[0]].term, Terminator::Halt);
    assert_eq!(p.functions[&l[1]].blocks[&l[1]].term, Terminator::Halt);
    assert_eq!(p.functions[&l[1]].blocks[&l[1]].insts.len(), 1);
}

#[test]
fn loop_blocks_and_branches() {
    // entry: mov ecx,4; L: dec ecx; jnz L; ret
    let (code, l) = asm(|a, _| {
        let mut lp = a.create_label();
        a.mov(ecx, 4u32).unwrap();
        a.set_label(&mut lp).unwrap();
        a.dec(ecx).unwrap();
        a.jne(lp).unwrap();
        a.ret().unwrap();
        vec![lp]
    });
    let p = discover(&img(code, vec![]), &[], &[]);
    let f = &p.functions[&CODE];
    let lp = l[0];
    assert_eq!(f.blocks[&CODE].term, Terminator::Fallthrough(lp));
    let ret = *f.blocks.keys().last().unwrap();
    assert_eq!(
        f.blocks[&lp].term,
        Terminator::Branch {
            taken: lp,
            not_taken: ret
        }
    );
}

fn order_test_image() -> (TestImage, Vec<u32>) {
    // Several functions reachable only from extra entries and hints, sharing
    // code (jumps into each other) plus vtable and immediate seeds.
    let (code, l) = asm(|a, x| {
        let mut f: Vec<CodeLabel> = (0..6).map(|_| a.create_label()).collect();
        let mut mid = a.create_label();
        a.ret().unwrap();
        a.set_label(&mut f[0]).unwrap();
        a.push(x[3]).unwrap();
        a.jmp(mid).unwrap();
        a.set_label(&mut f[1]).unwrap();
        a.call(f[2]).unwrap();
        a.mov(eax, 1u32).unwrap();
        a.set_label(&mut mid).unwrap();
        a.inc(eax).unwrap();
        a.ret().unwrap();
        a.set_label(&mut f[2]).unwrap();
        a.jmp(f[4]).unwrap();
        a.set_label(&mut f[3]).unwrap();
        a.call(f[5]).unwrap();
        a.ret().unwrap();
        a.set_label(&mut f[4]).unwrap();
        a.xor(eax, eax).unwrap();
        a.ret().unwrap();
        a.set_label(&mut f[5]).unwrap();
        a.ret().unwrap();
        f
    });
    let data = dwords(&[l[4], l[5]]);
    (img(code, data), l)
}

#[test]
fn seed_order_does_not_matter() {
    let (im, l) = order_test_image();
    let a = discover(&im, &[l[0], l[1]], &[l[2], l[4]]);
    let b = discover(&im, &[l[4], l[1]], &[l[2], l[0], l[1]]);
    let c = discover(&im, &[l[2]], &[l[4], l[1], l[0]]);
    assert_eq!(a, b);
    assert_eq!(a, c);
    let ips = |p: &Program| -> Vec<u32> {
        p.functions
            .values()
            .flat_map(|f| {
                f.blocks
                    .values()
                    .flat_map(|b| b.insts.iter().map(|i| i.ip32()))
            })
            .collect()
    };
    assert_eq!(ips(&a), ips(&b));
    assert!(a.functions.contains_key(&l[3]), "immediate seed accepted");
    assert!(a.functions.contains_key(&l[5]));
}

#[test]
fn census_counts_mnemonics() {
    let (code, _) = asm(|a, _| {
        let mut f = a.create_label();
        a.call(f).unwrap();
        a.ret().unwrap();
        a.set_label(&mut f).unwrap();
        a.mov(eax, 1u32).unwrap();
        a.mov(ebx, 2u32).unwrap();
        a.ret().unwrap();
        vec![f]
    });
    let p = discover(&img(code, vec![]), &[], &[]);
    let c = census(&p);
    let v: Vec<_> = c.iter().map(|(k, v)| (k.as_str(), *v)).collect();
    assert_eq!(v, vec![("Call", 1), ("Mov", 2), ("Ret", 2)]);
}

#[test]
fn discover_cli_with_profile() {
    let (code, _) = asm(|a, _| {
        let mut f = a.create_label();
        a.call(f).unwrap();
        a.ret().unwrap();
        a.set_label(&mut f).unwrap();
        a.mov(eax, 1u32).unwrap();
        a.ret().unwrap();
        vec![f]
    });
    // Code at 0x11000 in .text; .rdata (flagged executable) must not count as code.
    let rdata = [0xC3u8; 16];
    let xbe = xbe::testxbe::build_xbe(
        &[
            (".text", 0x11000, &code, 0x6),
            (".rdata", 0x12000, &rdata, 0x6),
        ],
        0x11000,
    );
    let sha: String = Sha1::digest(&xbe)
        .iter()
        .map(|b| format!("{b:02x}"))
        .collect();
    let t = tempfile::tempdir().unwrap();
    let iso = t.path().join("game (USA).iso");
    std::fs::write(&iso, xdvdfs::testimg::build_xiso(&[("default.xbe", &xbe)])).unwrap();
    let pd = t.path().join("profiles");
    std::fs::create_dir(&pd).unwrap();
    std::fs::write(
        pd.join(format!("{sha}.toml")),
        format!("name = \"T\"\nxbe_sha1 = \"{sha}\"\ncode_sections = [\".text\"]\n"),
    )
    .unwrap();
    let hints = t.path().join("hints.txt");
    std::fs::write(&hints, "# comment\n0x12000\n").unwrap();
    let census_path = t.path().join("census.json");
    let out = Command::new(env!("CARGO_BIN_EXE_xrecomp"))
        .arg("discover")
        .arg(&iso)
        .arg("--census")
        .arg(&census_path)
        .env("UC2_PROFILES", &pd)
        .output()
        .unwrap();
    assert!(
        out.status.success(),
        "{}",
        String::from_utf8_lossy(&out.stderr)
    );
    assert_eq!(
        String::from_utf8(out.stdout).unwrap(),
        "functions=2 blocks=2 instructions=4 rejected_seeds=0 bad_decodes=0\n"
    );
    let c: serde_json::Value =
        serde_json::from_slice(&std::fs::read(&census_path).unwrap()).unwrap();
    assert_eq!(c, serde_json::json!({"Call": 1, "Mov": 1, "Ret": 2}));

    // A hint into non-code (.rdata) is a definite seed: recorded as a bad decode.
    let out = Command::new(env!("CARGO_BIN_EXE_xrecomp"))
        .arg("discover")
        .arg(&iso)
        .arg("--hints")
        .arg(&hints)
        .env("UC2_PROFILES", &pd)
        .output()
        .unwrap();
    assert!(out.status.success());
    assert_eq!(
        String::from_utf8(out.stdout).unwrap(),
        "functions=3 blocks=3 instructions=4 rejected_seeds=0 bad_decodes=1\n"
    );
}

fn function_starts(p: &Program) -> Vec<u32> {
    p.functions.keys().copied().collect()
}

#[test]
fn integer_constant_mid_function_is_rejected() {
    // entry: call F; mov eax, MID; ret.   F: mov ecx,5; MID: inc eax; ret
    // MID is an instruction boundary inside definite code, but not at a
    // function-boundary position (previous byte is 0x00 of the imm32).
    let (code, l) = asm(|a, x| {
        let mut f = a.create_label();
        let mut mid = a.create_label();
        a.call(f).unwrap();
        a.mov(eax, x[1]).unwrap();
        a.ret().unwrap();
        a.set_label(&mut f).unwrap();
        a.mov(ecx, 5u32).unwrap();
        a.set_label(&mut mid).unwrap();
        a.inc(eax).unwrap();
        a.ret().unwrap();
        vec![f, mid]
    });
    let p = discover(&img(code, vec![]), &[], &[]);
    assert_eq!(function_starts(&p), vec![CODE, l[0]]);
    assert_eq!(p.rejected_seeds, 1);
}

#[test]
fn seed_inside_definite_instruction_is_rejected() {
    // A pushed pointer into the middle of a definite `mov ecx, imm32`
    // (whose immediate bytes happen to decode) is rejected even though
    // the byte before it is 0x90.
    let (code, l) = asm(|a, x| {
        let mut f = a.create_label();
        a.push(x[0] + 2).unwrap();
        a.ret().unwrap();
        a.set_label(&mut f).unwrap();
        a.mov(ecx, 0xC340_9090u32).unwrap(); // imm bytes: 90 90 40 c3
        a.ret().unwrap();
        vec![f]
    });
    let p = discover(&img(code, vec![]), &[l[0]], &[]);
    assert_eq!(function_starts(&p), vec![CODE, l[0]]);
    assert_eq!(p.rejected_seeds, 1);
}

#[test]
fn padded_callback_accepted_unpadded_rejected() {
    // entry: push CB; push NP; ret; int3 int3; CB: mov eax,1; ret; db 0; NP: ...
    let (code, l) = asm(|a, x| {
        let mut cb = a.create_label();
        let mut np = a.create_label();
        a.push(x[0]).unwrap();
        a.push(x[1]).unwrap();
        a.ret().unwrap();
        a.int3().unwrap();
        a.int3().unwrap();
        a.set_label(&mut cb).unwrap();
        a.mov(eax, 1u32).unwrap();
        a.ret().unwrap();
        a.db(&[0x00]).unwrap();
        a.set_label(&mut np).unwrap();
        a.mov(eax, 2u32).unwrap();
        a.ret().unwrap();
        vec![cb, np]
    });
    let p = discover(&img(code, vec![]), &[], &[]);
    assert_eq!(function_starts(&p), vec![CODE, l[0]]);
    assert_eq!(p.rejected_seeds, 1);
}

#[test]
fn implausible_instruction_rejects_seed() {
    // entry: push CB; ret; int3; CB: in al, dx; ret
    let (code, l) = asm(|a, x| {
        let mut cb = a.create_label();
        a.push(x[0]).unwrap();
        a.ret().unwrap();
        a.int3().unwrap();
        a.set_label(&mut cb).unwrap();
        a.in_(al, dx).unwrap();
        a.ret().unwrap();
        vec![cb]
    });
    let im = img(code, vec![]);
    let p = discover(&im, &[], &[]);
    assert_eq!(function_starts(&p), vec![CODE]);
    assert_eq!(p.rejected_seeds, 1);
    // Definite code is not filtered.
    let p = discover(&im, &[], &[l[0]]);
    assert_eq!(function_starts(&p), vec![CODE, l[0]]);
    assert!(p.bad_decodes.is_empty());
}

#[test]
fn seed_after_ret_of_other_function() {
    // Layout: entry: ret | int3 | A1: ret | A2: mov eax,2; ret | int3 | Z: push A1; ret
    // Data run [A2, Z]. A2 directly follows A1's ret; A1 is only seeded by
    // Z's push and is tried after A2, so the boundary test must not depend
    // on A1 having been accepted.
    let (code, l) = asm(|a, x| {
        let mut a1 = a.create_label();
        let mut a2 = a.create_label();
        let mut z = a.create_label();
        a.ret().unwrap();
        a.int3().unwrap();
        a.set_label(&mut a1).unwrap();
        a.ret().unwrap();
        a.set_label(&mut a2).unwrap();
        a.mov(eax, 2u32).unwrap();
        a.ret().unwrap();
        a.int3().unwrap();
        a.set_label(&mut z).unwrap();
        a.push(x[0]).unwrap();
        a.ret().unwrap();
        vec![a1, a2, z]
    });
    let p = discover(&img(code, dwords(&[l[1], l[2]])), &[], &[]);
    assert_eq!(function_starts(&p), vec![CODE, l[0], l[1], l[2]]);
    assert_eq!(p.rejected_seeds, 0);
}

#[test]
fn seed_after_ret_imm16_accepted() {
    // Thread start routine pushed by the entry, right after `ret 4` of an
    // undiscovered function (as at the real XBE's main-thread start).
    let (code, l) = asm(|a, x| {
        let mut t = a.create_label();
        a.push(x[0]).unwrap();
        a.ret().unwrap();
        a.int3().unwrap();
        a.mov(eax, dword_ptr(esp + 4)).unwrap();
        a.ret_1(4).unwrap();
        a.set_label(&mut t).unwrap();
        a.xor(eax, eax).unwrap();
        a.ret_1(4).unwrap();
        vec![t]
    });
    let p = discover(&img(code, vec![]), &[], &[]);
    assert_eq!(function_starts(&p), vec![CODE, l[0]]);
}

#[test]
fn implausible_filter_skips_callees() {
    // CB (padded) calls IO, which uses port I/O: IO is definite code (a call
    // target of accepted code), so only CB's own body is filtered.
    let (code, l) = asm(|a, x| {
        let mut cb = a.create_label();
        let mut io = a.create_label();
        a.push(x[0]).unwrap();
        a.ret().unwrap();
        a.int3().unwrap();
        a.set_label(&mut cb).unwrap();
        a.call(io).unwrap();
        a.ret().unwrap();
        a.set_label(&mut io).unwrap();
        a.mov(dx, 0x80c0u32).unwrap();
        a.in_(al, dx).unwrap();
        a.ret().unwrap();
        vec![cb, io]
    });
    let p = discover(&img(code, vec![]), &[], &[]);
    assert_eq!(function_starts(&p), vec![CODE, l[0], l[1]]);
    assert_eq!(p.rejected_seeds, 0);
}

#[test]
fn seed_after_non_terminator_ending_in_c3_is_rejected() {
    // C1 (R55): entry: call F; mov ecx, S; ret.   F: cmp eax,ebx (3B C3);
    // S: mov esi,eax; jne L; inc eax; L: ret.
    // The byte before S is C3, so a backward-decoded `ret` ends at S and the
    // boundary test passes, but `cmp eax,ebx` falls through into S: the
    // immediate is a data constant, not a function entry.
    let (code, l) = asm(|a, x| {
        let mut f = a.create_label();
        let mut s = a.create_label();
        let mut lab = a.create_label();
        a.call(f).unwrap();
        a.mov(ecx, x[1]).unwrap();
        a.ret().unwrap();
        a.set_label(&mut f).unwrap();
        a.db(&[0x3B, 0xC3]).unwrap(); // cmp eax, ebx
        a.set_label(&mut s).unwrap();
        a.mov(esi, eax).unwrap();
        a.jne(lab).unwrap();
        a.inc(eax).unwrap();
        a.set_label(&mut lab).unwrap();
        a.ret().unwrap();
        vec![f, s]
    });
    let p = discover(&img(code, vec![]), &[], &[]);
    assert_eq!(function_starts(&p), vec![CODE, l[0]]);
    assert_eq!(p.rejected_seeds, 1);
    let f = &p.functions[&l[0]];
    assert!(
        f.blocks
            .values()
            .all(|b| !matches!(b.term, Terminator::TailCall(_))),
        "F must not be split: {:?}",
        f.blocks
    );
    assert!(f.blocks[&l[0]].insts.iter().any(|i| i.ip32() == l[1]));
}

#[test]
fn seed_after_accepted_non_terminator_is_rejected() {
    // The falling-through instruction belongs to another accepted
    // speculative function tried after the seed (the check runs against
    // the full accepted closure). Layout:
    //   entry: ret | int3 | P: cmp eax,ebx (3B C3) | B: mov esi,eax; ret |
    //   int3 | A: xor eax,eax; jmp P
    // Data run [B, A]: B is tried first (lower address) and passes every
    // per-seed test; A's body then falls from P into B.
    let (code, l) = asm(|a, _| {
        let mut p = a.create_label();
        let mut b = a.create_label();
        let mut fa = a.create_label();
        a.ret().unwrap();
        a.int3().unwrap();
        a.set_label(&mut p).unwrap();
        a.db(&[0x3B, 0xC3]).unwrap();
        a.set_label(&mut b).unwrap();
        a.mov(esi, eax).unwrap();
        a.ret().unwrap();
        a.int3().unwrap();
        a.set_label(&mut fa).unwrap();
        a.xor(eax, eax).unwrap();
        a.jmp(p).unwrap();
        vec![p, b, fa]
    });
    let p = discover(&img(code, dwords(&[l[1], l[2]])), &[], &[]);
    assert_eq!(function_starts(&p), vec![CODE, l[2]]);
    assert_eq!(p.rejected_seeds, 1);
    let f = &p.functions[&l[2]];
    assert_eq!(f.blocks[&l[0]].term, Terminator::Ret { pop: 0 });
}

#[test]
fn seed_inside_accepted_instruction_is_rejected() {
    // A seed strictly inside an instruction of accepted speculative code
    // (not definite code) is rejected too. Data run [A, B]:
    //   entry: ret | int3 | A: mov ecx, 0xC3409090; ret
    // B = A+2 (bytes 90 40 C3 after a 90: `nop; inc eax; ret`).
    let (code, l) = asm(|a, _| {
        let mut fa = a.create_label();
        a.ret().unwrap();
        a.int3().unwrap();
        a.set_label(&mut fa).unwrap();
        a.mov(ecx, 0xC340_9090u32).unwrap(); // b9 90 90 40 c3
        a.ret().unwrap();
        vec![fa]
    });
    let p = discover(&img(code, dwords(&[l[0], l[0] + 2])), &[], &[]);
    assert_eq!(function_starts(&p), vec![CODE, l[0]]);
    assert_eq!(p.rejected_seeds, 1);
}

#[test]
fn int_2d_then_int3_is_one_unit() {
    // C2 (R56): `int 2Dh` (CD 2D) immediately followed by `int3` (CC) is the
    // XAPI debug-service trap; the kernel resumes past the CC, so the path
    // continues at +3:  entry: mov eax,1; int 2Dh; int3; leave; ret 4.
    // A data constant pointing just past the pair (previous byte CC) would
    // split the function and is rejected.
    let code = vec![
        0xB8, 0x01, 0x00, 0x00, 0x00, // mov eax, 1
        0xCD, 0x2D, // int 2Dh
        0xCC, // int3
        0xC9, // leave
        0xC2, 0x04, 0x00, // ret 4
    ];
    let p = discover(&img(code, dwords(&[CODE + 8, CODE + 8])), &[], &[]);
    assert_eq!(function_starts(&p), vec![CODE]);
    assert_eq!(p.rejected_seeds, 1);
    let f = &p.functions[&CODE];
    assert_eq!(f.blocks.len(), 1);
    let b = &f.blocks[&CODE];
    let ips: Vec<u32> = b.insts.iter().map(|i| i.ip32()).collect();
    assert_eq!(ips, vec![CODE, CODE + 5, CODE + 8, CODE + 9]);
    assert_eq!(b.term, Terminator::Ret { pop: 4 });

    // A standalone int3 still ends the path (R47), as does one after any
    // other interrupt.
    for code in [vec![0x90, 0xCC, 0xC3], vec![0xCD, 0x03, 0xCC, 0xC3]] {
        let p = discover(&img(code, vec![]), &[], &[]);
        let b = &p.functions[&CODE].blocks[&CODE];
        assert_eq!(b.term, Terminator::Halt);
        assert_eq!(b.insts.last().unwrap().mnemonic(), iced_x86::Mnemonic::Int3);
    }
}
