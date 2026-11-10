//! Text-level checks of control-flow lifting, plus a clang build of a whole
//! `TestImage` program's C (behaviour of jcc/loop/switch/ret is difftested
//! in `crates/difftest/tests/control.rs`).

use iced_x86::code_asm::*;
use iced_x86::{BlockEncoderOptions, IcedError, Instruction};
use std::collections::BTreeMap;
use std::path::Path;
use std::process::Command;
use xrecomp::discover::{Program, Terminator, discover};
use xrecomp::image::TestImage;
use xrecomp::lift::{
    LiftCtx, kernel_slots_from_xbe, lift_function, lift_snippet, lift_snippet_named, prototypes,
};

const F0: u32 = 0x0040_1000;
const F1: u32 = 0x0040_1100;
const F2: u32 = 0x0040_1200;
const F3: u32 = 0x0040_1300;
const F4: u32 = 0x0040_1400;
const F5: u32 = 0x0040_1500;
const F6: u32 = 0x0040_1600;
const THUNK: u32 = 0x0050_0000;

/// Assembles at `va` to a fixed point: `build` gets the addresses of the
/// labels it returned in the previous pass (for jump tables).
fn asm_at(
    va: u32,
    build: impl Fn(&mut CodeAssembler, &[u64]) -> Result<Vec<CodeLabel>, IcedError>,
) -> Vec<u8> {
    let mut ips = vec![va as u64; 16];
    for _ in 0..8 {
        let mut a = CodeAssembler::new(32).unwrap();
        let labels = build(&mut a, &ips).unwrap();
        let r = a
            .assemble_options(
                va as u64,
                BlockEncoderOptions::RETURN_NEW_INSTRUCTION_OFFSETS,
            )
            .unwrap();
        let new: Vec<u64> = labels.iter().map(|l| r.label_ip(l).unwrap()).collect();
        if new[..] == ips[..new.len()] {
            return r.inner.code_buffer;
        }
        ips = new;
        ips.resize(16, va as u64);
    }
    panic!("assembly did not reach a fixed point");
}

/// Seven functions exercising every control-flow shape:
/// F0 calls F1 F3 F4 F5 F6, a kernel slot, an unknown kernel slot, and two
/// indirect targets; F1 and F2 call each other; F2 loops by `jmp` to its own
/// start (R17); F3 tail-calls F1; F4 jumps indirectly; F5 is a switch with
/// its table after the `jmp` and `ret 8`s; F6 tail-jumps through a slot.
fn image() -> TestImage {
    let f0 = asm_at(F0, |a, _| {
        a.push(ebp)?;
        a.mov(ebp, esp)?;
        a.call(F1 as u64)?;
        a.call(dword_ptr(THUNK + 8))?;
        a.mov(ecx, dword_ptr(THUNK + 4))?;
        a.call(dword_ptr(THUNK + 12))?;
        a.call(eax)?;
        a.call(dword_ptr(esp + 4))?;
        a.call(F3 as u64)?;
        a.call(F4 as u64)?;
        a.call(F5 as u64)?;
        a.call(F6 as u64)?;
        a.pop(ebp)?;
        a.ret()?;
        Ok(vec![])
    });
    let f1 = asm_at(F1, |a, _| {
        let mut done = a.create_label();
        a.test(eax, eax)?;
        a.je(done)?;
        a.dec(eax)?;
        a.call(F2 as u64)?;
        a.set_label(&mut done)?;
        a.ret()?;
        Ok(vec![])
    });
    let f2 = asm_at(F2, |a, _| {
        let mut top = a.create_label();
        let mut out = a.create_label();
        a.set_label(&mut top)?;
        a.inc(eax)?;
        a.cmp(eax, 10)?;
        a.jae(out)?;
        a.jmp(top)?;
        a.set_label(&mut out)?;
        a.call(F1 as u64)?;
        a.ret()?;
        Ok(vec![])
    });
    let f3 = asm_at(F3, |a, _| {
        a.add(eax, 1)?;
        a.jmp(F1 as u64)?;
        Ok(vec![])
    });
    let f4 = asm_at(F4, |a, _| {
        let mut mem = a.create_label();
        a.test(ecx, ecx)?;
        a.je(mem)?;
        a.jmp(eax)?;
        a.set_label(&mut mem)?;
        a.jmp(dword_ptr(ecx + 8))?;
        Ok(vec![])
    });
    let f5 = asm_at(F5, |a, ips| {
        let mut table = a.create_label();
        let mut c0 = a.create_label();
        let mut c1 = a.create_label();
        let mut c2 = a.create_label();
        let mut def = a.create_label();
        a.cmp(eax, 2)?;
        a.ja(def)?;
        a.jmp(dword_ptr(eax * 4 + ips[0] as i32))?;
        a.set_label(&mut table)?;
        a.dd(&[ips[1] as u32, ips[2] as u32, ips[3] as u32])?;
        a.set_label(&mut c0)?;
        a.call(F1 as u64)?;
        a.ret()?;
        a.set_label(&mut c1)?;
        a.mov(eax, 5)?;
        a.ret_1(8)?;
        a.set_label(&mut c2)?;
        a.xor(eax, eax)?;
        a.set_label(&mut def)?;
        a.ret_1(8)?;
        Ok(vec![table, c0, c1, c2, def])
    });
    let f6 = asm_at(F6, |a, _| {
        a.jmp(dword_ptr(THUNK))?;
        Ok(vec![])
    });
    TestImage {
        code: vec![
            (F0, f0),
            (F1, f1),
            (F2, f2),
            (F3, f3),
            (F4, f4),
            (F5, f5),
            (F6, f6),
        ],
        data: vec![],
        entry: F0,
    }
}

fn ctx() -> LiftCtx<'static> {
    LiftCtx {
        kernel_thunk: THUNK..THUNK + 16,
        kernel_slots: BTreeMap::from([(THUNK, 1), (THUNK + 4, 49), (THUNK + 8, 187)]),
        check_ret: true,
        ..LiftCtx::default()
    }
}

fn program() -> Program {
    let p = discover(&image(), &[], &[]);
    let starts: Vec<u32> = p.functions.keys().copied().collect();
    assert_eq!(starts, vec![F0, F1, F2, F3, F4, F5, F6]);
    p
}

fn lift(p: &Program, f: u32, lcx: &LiftCtx) -> String {
    lift_function(p, &p.functions[&f], lcx).unwrap()
}

/// Instructions of function `f` in address order.
fn insts(p: &Program, f: u32) -> Vec<Instruction> {
    p.functions[&f]
        .blocks
        .values()
        .flat_map(|b| b.insts.iter().copied())
        .collect()
}

/// The C emitted for the instruction at `addr` (up to the next comment).
fn inst(c: &str, addr: u32) -> &str {
    let start = c
        .find(&format!("/* {addr:08x}:"))
        .unwrap_or_else(|| panic!("no instruction at {addr:#x}: {c}"));
    let rest = &c[start + 3..];
    let end = rest.find("/* ").unwrap_or(rest.len());
    &rest[..end]
}

/// The call instruction of `f` whose mnemonic text contains `what`.
fn call_in(p: &Program, f: u32, what: &str) -> Instruction {
    insts(p, f)
        .into_iter()
        .find(|i| i.to_string().starts_with("call") && i.to_string().contains(what))
        .unwrap_or_else(|| panic!("no call {what} in {f:#x}"))
}

#[test]
fn direct_call_pushes_the_return_address_then_calls() {
    let p = program();
    let lcx = ctx();
    let c = lift(&p, F0, &lcx);
    let i = call_in(&p, F0, "401100");
    let ret = i.next_ip32();
    let want = format!(
        "  ctx->r[ESP] -= 4;\n  M32(ctx->r[ESP]) = 0x{ret:08x}u;\n  f_00401100(ctx);\n  \
         if (ctx->eip != 0x{ret:08x}u) uc2_ret_mismatch(ctx, 0x{ret:08x}u, ctx->eip);\n"
    );
    assert!(inst(&c, i.ip32()).contains(&want), "{c}");

    // Without check_ret there is no mismatch check.
    let c = lift(&p, F0, &LiftCtx::default());
    assert!(!c.contains("uc2_ret_mismatch"), "{c}");
    assert!(c.contains("  f_00401100(ctx);\n"), "{c}");
}

#[test]
fn kernel_slot_call_lowers_to_kernel_call() {
    let p = program();
    let lcx = ctx();
    let c = lift(&p, F0, &lcx);
    let i = call_in(&p, F0, "500008");
    let ret = i.next_ip32();
    let want = format!(
        "  ctx->r[ESP] -= 4;\n  M32(ctx->r[ESP]) = 0x{ret:08x}u;\n  uc2_kernel_call(ctx, 187);\n"
    );
    assert!(inst(&c, i.ip32()).contains(&want), "{c}");
    // A load from a slot is an ordinary load.
    assert!(c.contains("M32((uint32_t)(0x500004u))"), "{c}");
    assert!(!c.contains("uc2_kernel_call(ctx, 49)"), "{c}");
    // A call through a thunk address with no slot is unimplemented.
    let i = call_in(&p, F0, "50000C");
    assert!(
        inst(&c, i.ip32()).contains(&format!(
            "uc2_unimpl(ctx, 0x{:08x}u, \"kernel slot\");",
            i.ip32()
        )),
        "{c}"
    );
    assert_eq!(lcx.unimpl.borrow().get("kernel slot"), Some(&1));
    // jmp [slot]: the return address is already on the stack.
    let c = lift(&p, F6, &lcx);
    assert!(c.contains("  uc2_kernel_call(ctx, 1);\n  return;\n"), "{c}");
}

#[test]
fn indirect_call_evaluates_the_target_before_the_push() {
    let p = program();
    let c = lift(&p, F0, &ctx());
    let i = call_in(&p, F0, "[esp+4]");
    let ret = i.next_ip32();
    let body = inst(&c, i.ip32());
    let want = format!(
        "    uint32_t t = M32((uint32_t)(ctx->r[ESP] + 0x4u));\n    ctx->r[ESP] -= 4;\n    \
         M32(ctx->r[ESP]) = 0x{ret:08x}u;\n    uc2_call_indirect(ctx, t);\n"
    );
    assert!(body.contains(&want), "{body}");
    assert!(
        body.contains(&format!("if (ctx->eip != 0x{ret:08x}u)")),
        "{body}"
    );
    let i = call_in(&p, F0, "eax");
    assert!(
        inst(&c, i.ip32()).contains("uint32_t t = ctx->r[EAX];"),
        "{c}"
    );
}

#[test]
fn call_to_unknown_function_goes_through_call_indirect() {
    let mut p = program();
    p.functions.remove(&F3);
    let lcx = ctx();
    let c = lift(&p, F0, &lcx);
    assert!(
        c.contains("  uc2_call_indirect(ctx, 0x00401300u);\n"),
        "{c}"
    );
    assert!(!c.contains("f_00401300"), "{c}");
    assert_eq!(
        lcx.unimpl.borrow().get("call to unknown function"),
        Some(&1)
    );
    assert!(
        !prototypes(&p, &p.functions[&F0])
            .iter()
            .any(|d| d.contains("00401300"))
    );
    // Snippets have no program: every direct call is unknown.
    let mut a = CodeAssembler::new(32).unwrap();
    a.call(0x0040_1000u64).unwrap();
    let code = a.assemble(0x0030_0000).unwrap();
    let lcx = LiftCtx::default();
    let c = lift_snippet_named(&code, 0x0030_0000, "s", &lcx).unwrap();
    assert!(c.contains("uc2_call_indirect(ctx, 0x00401000u);"), "{c}");
}

#[test]
fn ret_n_pops_into_eip_and_adds_4_plus_n() {
    let p = program();
    let c = lift(&p, F5, &ctx());
    assert!(
        c.contains("  ctx->eip = M32(ctx->r[ESP]);\n  ctx->r[ESP] += 12;\n  return;\n"),
        "{c}"
    );
    let c = lift(&p, F1, &ctx());
    assert!(
        c.contains("  ctx->eip = M32(ctx->r[ESP]);\n  ctx->r[ESP] += 4;\n  return;\n"),
        "{c}"
    );
}

#[test]
fn switch_is_a_c_switch_on_the_index_register() {
    let p = program();
    let f = &p.functions[&F5];
    let (sw, targets) = f
        .blocks
        .values()
        .find_map(|b| match &b.term {
            Terminator::Switch { targets, .. } => Some((b, targets.clone())),
            _ => None,
        })
        .expect("a switch block");
    assert_eq!(targets.len(), 3);
    let c = lift(&p, F5, &ctx());
    let jmp = sw.insts.last().unwrap().ip32();
    let mut want = String::from("  switch (ctx->r[EAX]) {\n");
    for (k, t) in targets.iter().enumerate() {
        want += &format!("  case {k}: goto L_{t:08x};\n");
    }
    want += &format!(
        "  default: uc2_unimpl(ctx, 0x{jmp:08x}u, \"switch out of range\"); return;\n  }}\n"
    );
    assert!(c.contains(&want), "{c}");
    for t in &targets {
        assert!(c.contains(&format!("L_{t:08x}:")), "{c}");
    }
}

#[test]
fn tail_call_self_loop_and_indirect_jump() {
    let p = program();
    let lcx = ctx();
    assert!(matches!(
        p.functions[&F3].blocks[&F3].term,
        Terminator::TailCall(F1)
    ));
    let c = lift(&p, F3, &lcx);
    assert!(c.contains("  f_00401100(ctx);\n  return;\n"), "{c}");

    let c = lift(&p, F2, &lcx);
    assert!(c.contains("L_00401200:"), "{c}");
    assert!(c.contains("  goto L_00401200;\n"), "{c}");

    let c = lift(&p, F4, &lcx);
    assert!(
        c.contains("  uc2_jump_indirect(ctx, ctx->r[EAX]);\n  return;\n"),
        "{c}"
    );
    assert!(
        c.contains("  uc2_jump_indirect(ctx, M32((uint32_t)(ctx->r[ECX] + 0x8u)));\n  return;\n"),
        "{c}"
    );
    // jcc: if (<cond>) goto taken;
    let c = lift(&p, F1, &lcx);
    assert!(c.contains("  if (ctx->zf) goto L_"), "{c}");
}

#[test]
fn prototypes_declare_every_known_callee() {
    let p = program();
    let d = prototypes(&p, &p.functions[&F0]);
    let want: Vec<String> = [F1, F3, F4, F5, F6]
        .iter()
        .map(|f| format!("void f_{f:08x}(GuestContext *ctx);"))
        .collect();
    assert_eq!(d, want);
    // Tail calls count; the function itself does not.
    let d = prototypes(&p, &p.functions[&F3]);
    assert_eq!(d, vec!["void f_00401100(GuestContext *ctx);".to_string()]);
    let d = prototypes(&p, &p.functions[&F2]);
    assert_eq!(d, vec!["void f_00401100(GuestContext *ctx);".to_string()]);
}

#[test]
fn loop_family_shapes() {
    let va = 0x0030_0000u32;
    // <op> +1; inc eax
    for (op, want) in [
        (
            0xE2u8,
            "  ctx->r[ECX] -= 1;\n  if (ctx->r[ECX] != 0) goto L_00300003;\n",
        ),
        (
            0xE1,
            "  ctx->r[ECX] -= 1;\n  if (ctx->r[ECX] != 0 && ctx->zf) goto L_00300003;\n",
        ),
        (
            0xE0,
            "  ctx->r[ECX] -= 1;\n  if (ctx->r[ECX] != 0 && !ctx->zf) goto L_00300003;\n",
        ),
        (0xE3, "  if (ctx->r[ECX] == 0) goto L_00300003;\n"),
    ] {
        let c = lift_snippet(&[op, 1, 0x40], va).unwrap();
        assert!(c.contains(want), "{c}");
    }
}

#[test]
fn undecodable_code_halts() {
    let lcx = LiftCtx::default();
    let c = lift_snippet_named(&[0xFF, 0xFF], 0x0030_0000, "h", &lcx).unwrap();
    assert!(
        c.contains("  uc2_unimpl(ctx, 0x00300000u, \"halt\");\n  return;\n"),
        "{c}"
    );
}

#[test]
fn kernel_slots_from_an_xbe() {
    let code = [0xC3u8];
    let bytes = xbe::testxbe::build_xbe_with_imports(
        &[(".text", 0x11000, &code, 6)],
        0x11000,
        &[1, 49, 187],
        xbe::XbeKind::Retail,
    );
    let x = xbe::Xbe::parse(bytes).unwrap();
    let k = x.kernel_thunk;
    assert_eq!(
        kernel_slots_from_xbe(&x),
        BTreeMap::from([(k, 1), (k + 4, 49), (k + 8, 187)])
    );
}

// ---- compile the whole program -------------------------------------------------------

const GENERATED_C_FLAGS: &[&str] = &[
    "-std=c11",
    "-O1",
    "-fPIC",
    "-fno-strict-aliasing",
    "-fwrapv",
    "-ffp-model=strict",
    "-mno-red-zone",
];

#[test]
fn whole_program_compiles_warning_free() {
    let p = program();
    let lcx = ctx();
    let mut decls = std::collections::BTreeSet::new();
    let mut bodies = String::new();
    for f in p.functions.values() {
        decls.extend(prototypes(&p, f));
        bodies += &lift_function(&p, f, &lcx).unwrap();
        bodies += "\n";
    }
    let mut c = String::from("#include <uc2rt/guest.h>\n\n");
    for d in &decls {
        c += d;
        c += "\n";
    }
    c += "\n";
    c += &bodies;

    let root = Path::new(env!("CARGO_MANIFEST_DIR")).join("../..");
    let dir = tempfile::tempdir().unwrap();
    let src = dir.path().join("program.c");
    std::fs::write(&src, &c).unwrap();
    let out = Command::new("clang")
        .args(GENERATED_C_FLAGS)
        .args([
            "-Wall",
            "-Wextra",
            "-Werror",
            "-shared",
            "-Wl,--no-undefined",
        ])
        .arg("-I")
        .arg(root.join("runtime/include"))
        .arg(&src)
        .arg(root.join("runtime/stub/stub_runtime.c"))
        .arg("-o")
        .arg(dir.path().join("program.so"))
        .output()
        .expect("clang");
    assert!(
        out.status.success() && out.stderr.is_empty(),
        "clang failed ({}):\n{}\n---\n{c}",
        out.status,
        String::from_utf8_lossy(&out.stderr)
    );
}
