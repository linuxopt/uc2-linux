//! Text-level checks of the string, atomic, `fs:` and system instruction
//! lifting, plus a clang build (warning-free, linked against the stub
//! runtime) that runs the lifted `cpuid`. Behaviour of the string, atomic
//! and `fs:` forms is difftested in `crates/difftest/tests/string_system.rs`.

use iced_x86::code_asm::*;
use std::path::Path;
use std::process::Command;
use xrecomp::lift::{LiftCtx, lift_snippet_named};

const VA: u32 = 0x0030_0000;

fn asm(f: impl FnOnce(&mut CodeAssembler) -> Result<(), IcedError>) -> Vec<u8> {
    let mut a = CodeAssembler::new(32).unwrap();
    f(&mut a).unwrap();
    a.assemble(VA as u64).unwrap()
}

/// Lifts `bytes` as `f`; also returns the unimplemented-instruction counts.
fn lift_bytes(bytes: &[u8]) -> (String, LiftCtx<'static>) {
    let lcx = LiftCtx::default();
    let c = lift_snippet_named(bytes, VA, "f", &lcx).unwrap();
    (c, lcx)
}

fn lift(f: impl FnOnce(&mut CodeAssembler) -> Result<(), IcedError>) -> String {
    let (c, lcx) = lift_bytes(&asm(f));
    assert!(lcx.unimpl.borrow().is_empty(), "unexpected unimpl: {c}");
    c
}

#[test]
fn cpuid_and_rdtsc_call_the_runtime() {
    let c = lift(|a| a.cpuid());
    assert!(c.contains("  uc2_cpuid(ctx);\n"), "{c}");
    let c = lift(|a| a.rdtsc());
    assert!(
        c.contains(
            "  {\n    uint64_t t = uc2_rdtsc(ctx);\n    ctx->r[EAX] = (uint32_t)t;\n    \
             ctx->r[EDX] = (uint32_t)(t >> 32);\n  }\n"
        ),
        "{c}"
    );
}

#[test]
fn privileged_instructions_call_uc2_privileged() {
    let forms: Vec<(Vec<u8>, &str)> = vec![
        (asm(|a| a.cli()), "Cli"),
        (asm(|a| a.sti()), "Sti"),
        (asm(|a| a.wbinvd()), "Wbinvd"),
        (asm(|a| a.invd()), "Invd"),
        (asm(|a| a.invlpg(byte_ptr(eax))), "Invlpg"),
        (asm(|a| a.rdmsr()), "Rdmsr"),
        (asm(|a| a.wrmsr()), "Wrmsr"),
        (asm(|a| a.clts()), "Clts"),
        (asm(|a| a.lgdt(fword_ptr(eax))), "Lgdt"),
        (asm(|a| a.lidt(fword_ptr(eax))), "Lidt"),
        (asm(|a| a.lldt(ax)), "Lldt"),
        (asm(|a| a.sldt(word_ptr(eax))), "Sldt"),
        (asm(|a| a.ltr(ax)), "Ltr"),
        (asm(|a| a.str(eax)), "Str"),
        (asm(|a| a.lmsw(ax)), "Lmsw"),
        (asm(|a| a.smsw(eax)), "Smsw"),
        (asm(|a| a.insb()), "Insb"),
        (asm(|a| a.rep().outsd()), "Outsd"),
        // mov cr0, eax / mov eax, cr3 / mov dr7, ecx / mov edx, dr6
        (vec![0x0F, 0x22, 0xC0], "Mov_cr_r32"),
        (vec![0x0F, 0x20, 0xD8], "Mov_r32_cr"),
        (vec![0x0F, 0x23, 0xF9], "Mov_dr_r32"),
        (vec![0x0F, 0x21, 0xF2], "Mov_r32_dr"),
        // mov [ecx], es / mov eax, ds / mov ds, eax / mov ds, [ecx] (66) /
        // mov ax, cs (66)
        (vec![0x8C, 0x01], "Mov_r32m16_Sreg"),
        (vec![0x8C, 0xD8], "Mov_r32m16_Sreg"),
        (vec![0x8E, 0xD8], "Mov_Sreg_r32m16"),
        (vec![0x66, 0x8E, 0x19], "Mov_Sreg_rm16"),
        (vec![0x66, 0x8C, 0xC8], "Mov_rm16_Sreg"),
    ];
    for (bytes, what) in forms {
        let (c, lcx) = lift_bytes(&bytes);
        assert!(
            c.contains(&format!(
                "  uc2_privileged(ctx, 0x00300000u, \"{what}\");\n"
            )),
            "{what}: {c}"
        );
        assert!(lcx.unimpl.borrow().is_empty(), "{what}: {c}");
    }
    // A segment-register read leaves its destination unchanged.
    let (c, _) = lift_bytes(&[0x8C, 0xD8]);
    assert!(!c.contains("ctx->r[EAX] ="), "{c}");
    // hlt ends the path after the call.
    let c = lift(|a| a.hlt());
    assert!(
        c.contains("  uc2_privileged(ctx, 0x00300000u, \"Hlt\");\n  return;\n"),
        "{c}"
    );
}

#[test]
fn far_jumps_call_uc2_privileged() {
    // sti; jmp far 8:0x300008 (the next instruction, a CS reload);
    // mov eax, ecx; ret
    let mut code = vec![0xFB, 0xEA, 0x08, 0x00, 0x30, 0x00, 0x08, 0x00];
    code.extend([0x89, 0xC8, 0xC3]);
    let (c, lcx) = lift_bytes(&code);
    assert!(lcx.unimpl.borrow().is_empty(), "{c}");
    let jmp = c
        .find("  uc2_privileged(ctx, 0x00300001u, \"Jmp_ptr1632\");\n")
        .expect(&c);
    assert!(
        c[jmp..].contains("ctx->r[EAX] = ctx->r[ECX];"),
        "execution continues at the offset: {c}"
    );
    // jmp far fword [ecx]: the offset is the first dword.
    let (c, lcx) = lift_bytes(&[0xFF, 0x29]);
    assert!(lcx.unimpl.borrow().is_empty(), "{c}");
    assert!(
        c.contains(
            "  uc2_privileged(ctx, 0x00300000u, \"Jmp_m1632\");\n  \
             uc2_jump_indirect(ctx, M32((uint32_t)(ctx->r[ECX])));\n  return;\n"
        ),
        "{c}"
    );
}

#[test]
fn port_io_passes_port_and_size() {
    let c = lift(|a| {
        a.in_(al, 0x60)?;
        a.out(dx, eax)?;
        a.in_(ax, dx)?;
        a.out(0x80, al)
    });
    for want in [
        "  ctx->eip = 0x00300000u;\n  uc2_port_in(ctx, 0x00300000u, 0x60u, 1);\n",
        "  ctx->eip = 0x00300002u;\n  uc2_port_out(ctx, 0x00300002u, (uint16_t)ctx->r[EDX], 4);\n",
        "  ctx->eip = 0x00300003u;\n  uc2_port_in(ctx, 0x00300003u, (uint16_t)ctx->r[EDX], 2);\n",
        "  ctx->eip = 0x00300005u;\n  uc2_port_out(ctx, 0x00300005u, 0x80u, 1);\n",
    ] {
        assert!(c.contains(want), "{want}: {c}");
    }
}

#[test]
fn sgdt_and_sidt_store_through_the_runtime() {
    let c = lift(|a| {
        a.sgdt(fword_ptr(eax + 8))?;
        a.sidt(fword_ptr(ebx))
    });
    assert!(
        c.contains("  uc2_store_table(ctx, 0x00300000u, (uint32_t)(ctx->r[EAX] + 0x8u), 0);\n"),
        "{c}"
    );
    assert!(
        c.contains("  uc2_store_table(ctx, 0x00300004u, (uint32_t)(ctx->r[EBX]), 1);\n"),
        "{c}"
    );
}

#[test]
fn interrupts() {
    // int 2Dh continues with the next instruction.
    let c = lift(|a| {
        a.int(0x2D)?;
        a.inc(eax)
    });
    assert!(
        c.contains("  uc2_interrupt(ctx, 0x00300000u, 0x2du);\n"),
        "{c}"
    );
    assert!(c.contains("ctx->r[EAX] = r;"), "{c}");
    // int3 (CC) calls the same entry point as `int 3` (CD 03) and ends the
    // path; it is not unimplemented.
    let c = lift(|a| a.int3());
    assert!(
        c.contains("  uc2_interrupt(ctx, 0x00300000u, 0x3u);\n  return;\n"),
        "{c}"
    );
    let c = lift(|a| a.db(&[0xCD, 0x03]));
    assert!(
        c.contains("  uc2_interrupt(ctx, 0x00300000u, 0x3u);\n"),
        "{c}"
    );
    // `int 2Dh; int3` is one unit (R56): one uc2_interrupt(.., 0x2d), then
    // execution continues after the CC; nothing is emitted for the CC.
    let c = lift(|a| {
        a.db(&[0xCD, 0x2D, 0xCC])?;
        a.leave()?;
        a.ret_1(4)
    });
    assert_eq!(c.matches("uc2_interrupt(").count(), 1, "{c}");
    assert!(
        c.contains("  uc2_interrupt(ctx, 0x00300000u, 0x2du);\n"),
        "{c}"
    );
    assert!(!c.contains("0x3u"), "{c}");
    assert!(c.contains("/* 00300003: leave */"), "{c}");
    assert!(c.contains("ctx->r[ESP] += 8;\n  return;"), "{c}");
    // A CC after another interrupt is a standalone int3.
    let c = lift(|a| a.db(&[0xCD, 0x03, 0xCC, 0x40]));
    assert!(
        c.contains("  uc2_interrupt(ctx, 0x00300002u, 0x3u);\n  return;\n"),
        "{c}"
    );
    assert!(!c.contains("inc eax"), "{c}");
    let (c, lcx) = lift_bytes(&[0xCE]);
    assert!(c.contains("uc2_unimpl(ctx, 0x00300000u, \"Into\");"), "{c}");
    assert_eq!(lcx.unimpl.borrow().get("Into"), Some(&1));
}

#[test]
fn fs_operands_add_fs_base() {
    let c = lift(|a| {
        a.mov(eax, dword_ptr(4).fs())?;
        a.mov(dword_ptr(8).fs(), ecx)
    });
    assert!(
        c.contains("ctx->r[EAX] = M32((uint32_t)(ctx->fs_base + 0x4u));"),
        "{c}"
    );
    assert!(
        c.contains("UC2_ST32((uint32_t)(ctx->fs_base + 0x8u), ctx->r[ECX]);"),
        "{c}"
    );
    // A string source honours its segment override.
    let (c, _) = lift_bytes(&[0x64, 0xAD]); // lods eax, fs:[esi]
    assert!(c.contains("ctx->fs_base +"), "{c}");
}

#[test]
fn repe_cmps_flags_only_when_an_iteration_ran() {
    let c = lift(|a| a.repe().cmpsb());
    let guard = c.find("if (n) {").expect("guarded comparison");
    for f in ["ctx->cf =", "ctx->zf =", "ctx->of ="] {
        assert!(c.find(f).expect(f) > guard, "{f} outside if (n): {c}");
    }
    // Without rep the flags are unconditional.
    let c = lift(|a| a.scasd());
    assert!(!c.contains("if (n)"), "{c}");
    assert!(c.contains("ctx->zf ="), "{c}");
}

#[test]
fn rep_movs_has_a_guarded_memmove_fast_path() {
    let c = lift(|a| a.rep().movsd());
    assert!(c.contains("memmove(uc2_mem + t, uc2_mem + "), "{c}");
    assert!(c.contains("!ctx->df"), "{c}");
    assert!(c.contains("ctx->r[ECX] = 0;"), "{c}");
}

#[test]
fn string_forms_outside_the_model_are_unimplemented() {
    // 67 F3 A4: rep movsb with 16-bit addressing (SI/DI/CX).
    let (c, lcx) = lift_bytes(&[0x67, 0xF3, 0xA4]);
    assert!(c.contains("\"Movsb\""), "{c}");
    assert_eq!(lcx.unimpl.borrow().get("Movsb"), Some(&1));
    // F2 0F 10 C1: SSE movsd xmm0, xmm1 is not a string move.
    let (c, _) = lift_bytes(&[0xF2, 0x0F, 0x10, 0xC1]);
    assert!(!c.contains("ESI"), "{c}");
}

#[test]
fn atomics_use_seq_cst_builtins() {
    for (bytes, want) in [
        (
            asm(|a| a.lock().add(dword_ptr(ebx + 8), ecx)),
            "__atomic_fetch_add(MA32(ad), b, __ATOMIC_SEQ_CST)",
        ),
        (
            asm(|a| a.lock().adc(word_ptr(ebx), 5)),
            "__atomic_compare_exchange_n(MA16(ad), &a, r, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)",
        ),
        (
            asm(|a| a.lock().xadd(byte_ptr(ebx), cl)),
            "__atomic_fetch_add(MA8(ad), b, __ATOMIC_SEQ_CST)",
        ),
        (
            asm(|a| a.xchg(dword_ptr(ebx), eax)),
            "__atomic_exchange_n(MA32(ad), b, __ATOMIC_SEQ_CST)",
        ),
        (
            asm(|a| a.lock().cmpxchg8b(qword_ptr(esi))),
            "__atomic_compare_exchange_n(MA64(ad), &m, ",
        ),
        (
            asm(|a| a.lock().bts(dword_ptr(ebx), 3)),
            "__atomic_fetch_or(MA32(ad), ",
        ),
    ] {
        let (c, lcx) = lift_bytes(&bytes);
        assert!(c.contains(want), "{want}: {c}");
        assert!(lcx.unimpl.borrow().is_empty(), "{c}");
    }
}

/// Every form above compiles warning-free with the generated-code flags and
/// links against the stub runtime; the lifted `cpuid` returns the stub's
/// Pentium III identification (lifted only: the host CPU differs).
#[test]
fn generated_c_builds_and_cpuid_reports_genuine_intel() {
    let snippets: Vec<Vec<u8>> = vec![
        asm(|a| {
            a.xor(eax, eax)?;
            a.cpuid()
        }),
        asm(|a| {
            a.rdtsc()?;
            a.cli()?;
            a.in_(al, 0x60)?;
            a.out(dx, eax)?;
            a.sgdt(fword_ptr(eax))?;
            a.int(0x2D)?;
            a.mov(eax, dword_ptr(4).fs())?;
            a.int3()
        }),
        asm(|a| {
            a.rep().movsb()?;
            a.rep().movsw()?;
            a.rep().movsd()?;
            a.rep().stosb()?;
            a.rep().stosw()?;
            a.rep().stosd()?;
            a.rep().lodsb()?;
            a.lodsw()?;
            a.repe().cmpsb()?;
            a.repne().cmpsw()?;
            a.cmpsd()?;
            a.repne().scasb()?;
            a.repe().scasw()?;
            a.scasd()?;
            a.movsb()?;
            a.stosd()
        }),
        asm(|a| {
            a.lock().add(dword_ptr(ebx), ecx)?;
            a.lock().sbb(byte_ptr(ebx), 7)?;
            a.lock().neg(word_ptr(ebx))?;
            a.lock().not(dword_ptr(ebx))?;
            a.lock().inc(byte_ptr(ebx))?;
            a.lock().xadd(word_ptr(ebx), dx)?;
            a.lock().cmpxchg(dword_ptr(ebx), edx)?;
            a.lock().cmpxchg8b(qword_ptr(ebx))?;
            a.lock().btr(dword_ptr(ebx), ecx)?;
            a.lock().btc(word_ptr(ebx), 9)?;
            a.xchg(byte_ptr(ebx), ah)
        }),
    ];
    let mut c = String::from("#include <uc2rt/guest.h>\n#include <stdio.h>\n\n");
    for (k, bytes) in snippets.iter().enumerate() {
        let lcx = LiftCtx::default();
        c += &lift_snippet_named(bytes, VA, &format!("f{k}"), &lcx).unwrap();
    }
    c += r#"
int main(void) {
  GuestContext ctx = {0};
  f0(&ctx);
  char v[13];
  memcpy(v, &ctx.r[EBX], 4); memcpy(v + 4, &ctx.r[EDX], 4); memcpy(v + 8, &ctx.r[ECX], 4);
  v[12] = 0;
  printf("%s\n", v);
  return 0;
}
"#;
    let root = Path::new(env!("CARGO_MANIFEST_DIR")).join("../..");
    let dir = tempfile::tempdir().unwrap();
    let src = dir.path().join("system.c");
    std::fs::write(&src, &c).unwrap();
    let bin = dir.path().join("system");
    let out = Command::new("clang")
        .args([
            "-std=c11",
            "-O1",
            "-fPIC",
            "-fno-strict-aliasing",
            "-fwrapv",
            "-ffp-model=strict",
            "-mno-red-zone",
            "-Wall",
            "-Wextra",
            "-Werror",
        ])
        .arg("-I")
        .arg(root.join("runtime/include"))
        .arg(&src)
        .arg(root.join("runtime/stub/stub_runtime.c"))
        .arg("-o")
        .arg(&bin)
        .output()
        .expect("clang");
    assert!(
        out.status.success() && out.stderr.is_empty(),
        "clang failed ({}):\n{}\n---\n{c}",
        out.status,
        String::from_utf8_lossy(&out.stderr)
    );
    let run = Command::new(&bin).output().expect("run");
    assert!(run.status.success(), "{run:?}");
    assert_eq!(String::from_utf8_lossy(&run.stdout), "GenuineIntel\n");
}

#[test]
fn popfd_if() {
    // popfd keeps IF out of its uc2_eflags_set mask (R27) and reports the
    // popped IF to the runtime, which gates preemption on it (Task 4).
    let c = lift(|a| a.popfd());
    assert!(c.contains("uc2_eflags_set(ctx, (v & 0x244cd5u)"), "{c}");
    assert!(
        c.contains(&format!("uc2_set_if(ctx, 0x{VA:08x}u, (v >> 9) & 1u);")),
        "{c}"
    );
    // After the flags are written, so pushfd in between sees the other bits.
    let set = c.find("uc2_eflags_set(").unwrap();
    assert!(c.find("uc2_set_if(").unwrap() > set, "{c}");
}
