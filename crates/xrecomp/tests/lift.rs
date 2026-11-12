use iced_x86::code_asm::*;
use std::collections::BTreeMap;
use xrecomp::discover::discover;
use xrecomp::image::TestImage;
use xrecomp::lift::{LiftCtx, lift_function, lift_snippet, lift_snippet_named};
use xrecomp::profile::{FuncInfo, Profile};

const VA: u32 = 0x0030_0000;

fn asm(f: impl FnOnce(&mut CodeAssembler)) -> Vec<u8> {
    let mut a = CodeAssembler::new(32).unwrap();
    f(&mut a);
    a.assemble(VA as u64).unwrap()
}

#[test]
fn add_eax_ecx_golden() {
    let code = asm(|a| a.add(eax, ecx).unwrap());
    let c = lift_snippet(&code, VA).unwrap();
    let want = "\
void f_00300000(GuestContext *ctx) {
  (void)ctx;
  if (__builtin_expect(ctx->preempt, 0)) uc2_safepoint(ctx);
  /* 00300000: add eax,ecx */
  {
    uint32_t a = ctx->r[EAX], b = ctx->r[ECX], r = a + b;
    ctx->r[EAX] = r;
    ctx->cf = r < a;
    ctx->pf = uc2_parity(r);
    ctx->af = ((a ^ b ^ r) >> 4) & 1;
    ctx->zf = r == 0;
    ctx->sf = (r >> 31) & 1;
    ctx->of = ((~(a ^ b) & (a ^ r)) >> 31) & 1;
  }
  return;
}
";
    assert_eq!(c, want);
}

#[test]
fn flags_killed_by_a_later_add_are_not_emitted() {
    let code = asm(|a| {
        a.add(eax, ecx).unwrap();
        a.add(eax, edx).unwrap();
    });
    let c = lift_snippet(&code, VA).unwrap();
    assert_eq!(c.matches("ctx->zf =").count(), 1, "{c}");
    assert_eq!(c.matches("ctx->cf =").count(), 1, "{c}");
}

#[test]
fn unsupported_instruction_emits_unimpl_and_is_counted() {
    let code = asm(|a| {
        a.daa().unwrap();
        a.daa().unwrap();
        a.nop().unwrap();
    });
    let lcx = LiftCtx::default();
    let c = lift_snippet_named(&code, VA, "case_7", &lcx).unwrap();
    assert!(c.starts_with("void case_7(GuestContext *ctx) {"), "{c}");
    assert!(c.contains("uc2_unimpl(ctx, 0x00300000u, \"Daa\");"), "{c}");
    assert_eq!(lcx.unimpl.borrow().get("Daa"), Some(&2));
}

#[test]
fn function_flags_dead_at_ret_unless_profile_says_live_out() {
    let code = asm(|a| {
        a.add(eax, ecx).unwrap();
        a.ret().unwrap();
    });
    let img = TestImage {
        code: vec![(VA, code)],
        data: vec![],
        entry: VA,
    };
    let p = discover(&img, &[], &[]);
    let f = &p.functions[&VA];

    let lcx = LiftCtx::default();
    let c = lift_function(&p, f, &lcx).unwrap();
    assert!(c.starts_with("void f_00300000(GuestContext *ctx) {"), "{c}");
    assert!(!c.contains("ctx->zf"), "flags are dead at ret: {c}");

    let profile = Profile {
        name: "t".into(),
        xbe_sha1: "00".into(),
        code_sections: vec![],
        extra_entries: vec![],
        exclude_functions: vec![],
        allow: vec![],
        functions: BTreeMap::from([(
            VA,
            FuncInfo {
                name: "f".into(),
                flags_live_out: true,
                hle: None,
                trace: false,
                hook: None,
                hook_exit: None,
            },
        )]),
    };
    let lcx = LiftCtx {
        profile: Some(&profile),
        ..LiftCtx::default()
    };
    let c = lift_function(&p, f, &lcx).unwrap();
    assert!(c.contains("ctx->zf = r == 0;"), "{c}");
}

#[test]
fn loop_edge_emits_label_and_goto() {
    let code = asm(|a| {
        let mut top = a.create_label();
        a.set_label(&mut top).unwrap();
        a.nop().unwrap();
        a.jmp(top).unwrap();
    });
    let c = lift_snippet(&code, VA).unwrap();
    assert!(c.contains("L_00300000:"), "{c}");
    assert!(c.contains("goto L_00300000;"), "{c}");
}

#[test]
fn labels_only_for_goto_targets() {
    let code = asm(|a| {
        a.mov(eax, ebx).unwrap();
    });
    let c = lift_snippet(&code, VA).unwrap();
    assert!(!c.contains("L_"), "{c}");
}

/// C1 (R55): `cmp eax,ebx` falling through into another function whose
/// entry reads ZF materialises ZF before the tail call.
///   F: call G; cmp eax,ebx   (falls into G)
///   G: mov esi,eax; jne L; inc eax; L: ret
#[test]
fn fallthrough_tail_call_keeps_flags_the_target_reads() {
    use xrecomp::liveness::entry_live_ins;
    let code = asm(|a| {
        let mut g = a.create_label();
        let mut l = a.create_label();
        a.call(g).unwrap();
        a.db(&[0x3B, 0xC3]).unwrap(); // cmp eax, ebx
        a.set_label(&mut g).unwrap();
        a.mov(esi, eax).unwrap();
        a.jne(l).unwrap();
        a.inc(eax).unwrap();
        a.set_label(&mut l).unwrap();
        a.ret().unwrap();
    });
    let img = TestImage {
        code: vec![(VA, code)],
        data: vec![],
        entry: VA,
    };
    let p = discover(&img, &[], &[]);
    let g = VA + 7;
    assert!(p.functions.contains_key(&g));
    let f = &p.functions[&VA];
    let live = entry_live_ins(&p, &|_| false);
    let lcx = LiftCtx {
        entry_live: Some(&live),
        ..LiftCtx::default()
    };
    let c = lift_function(&p, f, &lcx).unwrap();
    let cmp = c.find("/* 00300005: cmp eax,ebx */").expect("cmp comment");
    let call = c.find("f_00300007(ctx);\n  return;").expect("tail call");
    assert!(
        c[cmp..call].contains("ctx->zf ="),
        "ZF must be materialised: {c}"
    );
}

/// R11b: the preemption poll runs at function entry and at loop headers
/// (blocks a backward branch targets), right after the label; blocks that
/// are only reached forward have none.
#[test]
fn safepoints_at_entry_and_loop_heads() {
    const POLL: &str = "  if (__builtin_expect(ctx->preempt, 0)) uc2_safepoint(ctx);\n";
    // entry: dec ecx; jnz entry (the entry is also the loop header)
    let mut a = CodeAssembler::new(32).unwrap();
    let mut top = a.create_label();
    a.set_label(&mut top).unwrap();
    a.dec(ecx).unwrap();
    a.jnz(top).unwrap();
    let c = lift_snippet(&a.assemble(VA as u64).unwrap(), VA).unwrap();
    assert_eq!(c.matches(POLL).count(), 1, "{c}");
    assert!(
        c.contains(&format!("L_{VA:08x}:;\n{POLL}  /* {VA:08x}: dec ecx */")),
        "{c}"
    );

    // mov eax,0; L1: inc eax; cmp eax,10; jb L1; test eax,eax; je SKIP; nop; SKIP: ret
    let mut a = CodeAssembler::new(32).unwrap();
    let (mut l1, mut skip) = (a.create_label(), a.create_label());
    a.mov(eax, 0).unwrap();
    a.set_label(&mut l1).unwrap();
    a.inc(eax).unwrap();
    a.cmp(eax, 10).unwrap();
    a.jb(l1).unwrap();
    a.test(eax, eax).unwrap();
    a.je(skip).unwrap();
    a.nop().unwrap();
    a.set_label(&mut skip).unwrap();
    a.ret().unwrap();
    let r = a
        .assemble_options(
            VA as u64,
            iced_x86::BlockEncoderOptions::RETURN_NEW_INSTRUCTION_OFFSETS,
        )
        .unwrap();
    let c = lift_snippet(&r.inner.code_buffer, VA).unwrap();
    let l1_va = r.label_ip(&l1).unwrap() as u32;
    let skip_va = r.label_ip(&skip).unwrap() as u32;
    // Entry: the poll comes first, before the first instruction.
    assert!(
        c.starts_with(&format!(
            "void f_{VA:08x}(GuestContext *ctx) {{\n  (void)ctx;\n{POLL}  /* {VA:08x}: mov eax,0 */"
        )),
        "{c}"
    );
    // The loop header has it right after its label.
    assert!(c.contains(&format!("L_{l1_va:08x}:;\n{POLL}")), "{c}");
    // The forward-only target has a label but no poll.
    assert!(
        c.contains(&format!("L_{skip_va:08x}:;\n  /* {skip_va:08x}: ret */")),
        "{c}"
    );
    assert_eq!(c.matches(POLL).count(), 2, "{c}");
}

/// R11b: a switch-table arm that jumps back to a lower address is a loop
/// back edge, so its target gets the poll (the table is the only edge).
#[test]
fn switch_back_edge_target_gets_a_safepoint() {
    use iced_x86::{Decoder, DecoderOptions};
    use xrecomp::discover::{Block, Function, Program, Terminator};
    const POLL: &str = "  if (__builtin_expect(ctx->preempt, 0)) uc2_safepoint(ctx);\n";
    const TABLE: u32 = 0x0031_0000;
    // VA: mov eax,1; B: dec eax; jmp [eax*4 + TABLE]; D: ret
    let mut a = CodeAssembler::new(32).unwrap();
    let (mut b, mut d) = (a.create_label(), a.create_label());
    a.mov(eax, 1).unwrap();
    a.set_label(&mut b).unwrap();
    a.dec(eax).unwrap();
    a.jmp(dword_ptr(eax * 4 + TABLE as i32)).unwrap();
    a.set_label(&mut d).unwrap();
    a.ret().unwrap();
    let r = a
        .assemble_options(
            VA as u64,
            iced_x86::BlockEncoderOptions::RETURN_NEW_INSTRUCTION_OFFSETS,
        )
        .unwrap();
    let (b_va, d_va) = (
        r.label_ip(&b).unwrap() as u32,
        r.label_ip(&d).unwrap() as u32,
    );
    let insts: Vec<_> = Decoder::with_ip(32, &r.inner.code_buffer, VA as u64, DecoderOptions::NONE)
        .into_iter()
        .collect();
    let in_range = |lo: u32, hi: u32| -> Vec<_> {
        insts
            .iter()
            .filter(|i| (lo..hi).contains(&i.ip32()))
            .cloned()
            .collect()
    };
    let end = VA + r.inner.code_buffer.len() as u32;
    let mut blocks = BTreeMap::new();
    blocks.insert(
        VA,
        Block {
            start: VA,
            insts: in_range(VA, b_va),
            term: Terminator::Fallthrough(b_va),
        },
    );
    blocks.insert(
        b_va,
        Block {
            start: b_va,
            insts: in_range(b_va, d_va),
            // Arm 0 goes back to B (a lower address than the jmp), arm 1 forward to D.
            term: Terminator::Switch {
                table: TABLE,
                targets: vec![b_va, d_va],
            },
        },
    );
    blocks.insert(
        d_va,
        Block {
            start: d_va,
            insts: in_range(d_va, end),
            term: Terminator::Ret { pop: 0 },
        },
    );
    let f = Function { start: VA, blocks };
    assert!(xrecomp::lift::loop_heads(&f).contains(&b_va));
    assert!(!xrecomp::lift::loop_heads(&f).contains(&d_va));
    let mut p = Program::default();
    p.functions.insert(VA, f.clone());
    let c = lift_function(&p, &f, &LiftCtx::default()).unwrap();
    assert!(c.contains(&format!("  case 0u: goto L_{b_va:08x};")), "{c}");
    assert!(
        c.contains(&format!(
            "L_{b_va:08x}:;\n{POLL}  /* {b_va:08x}: dec eax */"
        )),
        "{c}"
    );
    assert!(
        c.contains(&format!("L_{d_va:08x}:;\n  /* {d_va:08x}: ret */")),
        "{c}"
    );
    assert_eq!(c.matches(POLL).count(), 2, "entry and B only: {c}");
}
