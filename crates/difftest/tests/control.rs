//! Differential tests of control-flow lifting (Task 11): jcc, the loop
//! family, in-snippet jump tables, and `ret`/`ret n`.
//!
//! Calls, tail calls and indirect jumps leave the snippet through runtime
//! entry points the stub runtime aborts in; they are checked at the text
//! level in `crates/xrecomp/tests/lift_control.rs`.

use difftest::{CODE, Case, STATUS_FLAGS, case_from_bytes, native_available, run_cases};
use iced_x86::code_asm::*;
use iced_x86::{BlockEncoderOptions, Code, Decoder, DecoderOptions, IcedError};

macro_rules! require_native {
    () => {
        if let Err(why) = native_available() {
            eprintln!("skipping: {why}");
            return;
        }
    };
}

/// The 16 fixed input vectors (as in `int.rs`).
const V: [u32; 16] = [
    0,
    1,
    0x7F,
    0x80,
    0xFF,
    0x7FFF,
    0x8000,
    0xFFFF,
    0x7FFF_FFFF,
    0x8000_0000,
    0xFFFF_FFFF,
    0x1234_5678,
    0xDEAD_BEEF,
    31,
    32,
    33,
];

const EAX: usize = 0;
const ECX: usize = 1;
const EDX: usize = 2;
const ESI: usize = 6;

const ZF: u32 = 1 << 6;

fn check(family: &str, cases: &[Case]) {
    let t = std::time::Instant::now();
    let m = run_cases(cases);
    eprintln!("{family}: {} cases in {:?}", cases.len(), t.elapsed());
    let shown: Vec<_> = m.iter().take(40).collect();
    assert!(
        m.is_empty(),
        "{family}: {} mismatches, first {}:\n{shown:#?}",
        m.len(),
        shown.len()
    );
}

/// Assembles at [`CODE`] to a fixed point: `build` gets the snippet's end
/// address and the addresses of the labels it returned in the previous
/// pass, so code can name the end and embed absolute label addresses
/// (jump tables) in data.
fn assemble(
    build: impl Fn(&mut CodeAssembler, u64, &[u64]) -> Result<Vec<CodeLabel>, IcedError>,
) -> Vec<u8> {
    let (mut end, mut ips) = (CODE as u64, vec![CODE as u64; 16]);
    for _ in 0..8 {
        let mut a = CodeAssembler::new(32).unwrap();
        let labels = build(&mut a, end, &ips).unwrap();
        let r = a
            .assemble_options(
                CODE as u64,
                BlockEncoderOptions::RETURN_NEW_INSTRUCTION_OFFSETS,
            )
            .unwrap();
        let new_ips: Vec<u64> = labels.iter().map(|l| r.label_ip(l).unwrap()).collect();
        let new_end = CODE as u64 + r.inner.code_buffer.len() as u64;
        if new_end == end && new_ips[..] == ips[..new_ips.len()] {
            return r.inner.code_buffer;
        }
        (end, ips) = (new_end, new_ips);
        ips.resize(16, CODE as u64);
    }
    panic!("assembly did not reach a fixed point");
}

// ---- jcc ------------------------------------------------------------------------------

const CONDS: [&str; 16] = [
    "o", "no", "b", "ae", "e", "ne", "be", "a", "s", "ns", "p", "np", "l", "ge", "le", "g",
];

/// Whether `j<CONDS[cc]>` is taken with these flag values.
fn taken(cc: usize, cf: bool, pf: bool, zf: bool, sf: bool, of: bool) -> bool {
    let t = match cc >> 1 {
        0 => of,
        1 => cf,
        2 => zf,
        3 => cf | zf,
        4 => sf,
        5 => pf,
        6 => sf ^ of,
        _ => zf | (sf ^ of),
    };
    t ^ (cc & 1 == 1)
}

/// `jcc` (opcode 0x70 + cc) over `inc ecx` to the end: ECX tells which
/// path ran.
fn jcc_skip(cc: usize) -> Vec<u8> {
    vec![0x70 + cc as u8, 0x01, 0x41]
}

#[test]
fn jcc_after_cmp_over_the_vectors() {
    require_native!();
    let mut cases = Vec::new();
    for (cc, name) in CONDS.iter().enumerate() {
        let (mut yes, mut no) = (0, 0);
        for a in V {
            for b in V {
                // cmp eax, edx
                let mut code = vec![0x39, 0xD0];
                code.extend(jcc_skip(cc));
                let mut c = case_from_bytes(&format!("cmp; j{name} [{a:#x},{b:#x}]"), code);
                c.init.regs[EAX] = a;
                c.init.regs[EDX] = b;
                cases.push(c);
                let r = a.wrapping_sub(b);
                let t = taken(
                    cc,
                    a < b,
                    (r as u8).count_ones().is_multiple_of(2),
                    r == 0,
                    r >> 31 == 1,
                    ((a ^ b) & (a ^ r)) >> 31 == 1,
                );
                if t {
                    yes += 1;
                } else {
                    no += 1;
                }
            }
        }
        assert!(yes > 0 && no > 0, "j{name}: taken {yes}, not taken {no}");
    }
    assert_eq!(cases.len(), 16 * 256);
    check("jcc after cmp", &cases);
}

#[test]
fn jcc_over_every_flag_combination() {
    require_native!();
    let mut cases = Vec::new();
    for (cc, name) in CONDS.iter().enumerate() {
        for k in 0..32u32 {
            let fl = [0, 2, 6, 7, 11]
                .iter()
                .enumerate()
                .fold(0x2, |e, (b, &bit)| e | ((k >> b) & 1) << bit);
            let mut c = case_from_bytes(&format!("j{name} [{fl:#x}]"), jcc_skip(cc));
            c.init.eflags = fl;
            cases.push(c);
        }
    }
    check("jcc flags", &cases);
}

#[test]
fn jcc_rel32_backward_and_forward() {
    require_native!();
    // A countdown loop with a near (rel32) backward jnz and a near forward
    // jcc over a long body.
    let code = assemble(|a, end, _| {
        let mut top = a.create_label();
        a.set_label(&mut top)?;
        a.add(eax, 3)?;
        a.cmp(eax, edx)?;
        a.jl(end)?;
        for _ in 0..40 {
            a.nop_1(dword_ptr(eax + 0x1000))?;
        }
        a.dec(ecx)?;
        a.jne(top)?;
        Ok(vec![top])
    });
    let codes: Vec<Code> = Decoder::with_ip(32, &code, CODE as u64, DecoderOptions::NONE)
        .into_iter()
        .map(|i| i.code())
        .collect();
    assert!(
        codes.contains(&Code::Jl_rel32_32) && codes.contains(&Code::Jne_rel32_32),
        "near jcc forms expected: {codes:?}"
    );
    let mut cases = Vec::new();
    // (ECX, EAX, EDX): exit by jl at once, run the countdown out, exit by
    // jl after a signed overflow.
    for (n, a, d) in [(1, 0, 100), (5, 0, 7), (5, 10, 0), (10, 0x7FFF_FFF0, 5)] {
        let mut c = case_from_bytes(
            &format!("near jcc loop n={n} eax={a:#x} edx={d}"),
            code.clone(),
        );
        c.init.regs[ECX] = n;
        c.init.regs[EAX] = a;
        c.init.regs[EDX] = d;
        cases.push(c);
    }
    check("near jcc", &cases);
}

// ---- loop loope loopne jecxz ---------------------------------------------------------

const ECX_VALS: [u32; 5] = [0, 1, 5, 0x1_0000, 0xFFFF_FFFF];

#[test]
fn loop_family_single_step() {
    require_native!();
    let mut cases = Vec::new();
    // <op> +1 over `inc eax`.
    for (op, name) in [
        (0xE2u8, "loop"),
        (0xE1, "loope"),
        (0xE0, "loopne"),
        (0xE3, "jecxz"),
    ] {
        for n in ECX_VALS {
            for zf in [0, ZF] {
                let mut c =
                    case_from_bytes(&format!("{name} ecx={n:#x} zf={zf}"), vec![op, 1, 0x40]);
                c.init.regs[ECX] = n;
                c.init.eflags = (c.init.eflags & !ZF) | zf;
                cases.push(c);
            }
        }
    }
    check("loop single step", &cases);
}

#[test]
fn loop_family_backward() {
    require_native!();
    let mut cases = Vec::new();
    // top: inc edx; cmp edx, 8; jae end; test edx, esi; <op> top
    // ECX = 0 wraps, so the cmp bounds the iteration count.
    for name in ["loop", "loope", "loopne"] {
        let code = assemble(|a, end, _| {
            let mut top = a.create_label();
            a.set_label(&mut top)?;
            a.inc(edx)?;
            a.cmp(edx, 8)?;
            a.jae(end)?;
            a.test(edx, esi)?;
            match name {
                "loop" => a.loop_(top)?,
                "loope" => a.loope(top)?,
                _ => a.loopne(top)?,
            }
            Ok(vec![top])
        });
        for n in [0, 1, 5] {
            for mask in [0, 1, 2, 0xFF] {
                let mut c =
                    case_from_bytes(&format!("{name} back ecx={n} esi={mask:#x}"), code.clone());
                c.init.regs[ECX] = n;
                c.init.regs[EDX] = 0;
                c.init.regs[ESI] = mask;
                cases.push(c);
            }
        }
    }
    check("loop backward", &cases);
}

// ---- switch ---------------------------------------------------------------------------

/// MSVC-style switch with its table right after the `jmp` (R29):
///   cmp eax, 4; ja default; jmp [eax*4 + table]
///   table: c0, c1, c2, c1, end
///   c0..c2: add edx, k; jmp end     default: add edx, 100
fn switch_code() -> Vec<u8> {
    assemble(|a, end, ips| {
        let mut table = a.create_label();
        let mut c0 = a.create_label();
        let mut c1 = a.create_label();
        let mut c2 = a.create_label();
        let mut default = a.create_label();
        a.cmp(eax, 4)?;
        a.ja(default)?;
        a.jmp(dword_ptr(eax * 4 + ips[0] as i32))?;
        a.set_label(&mut table)?;
        a.dd(&[
            ips[1] as u32,
            ips[2] as u32,
            ips[3] as u32,
            ips[2] as u32,
            end as u32,
        ])?;
        for (l, k) in [(&mut c0, 1), (&mut c1, 2), (&mut c2, 3)] {
            a.set_label(l)?;
            a.add(edx, k)?;
            a.jmp(end)?;
        }
        a.set_label(&mut default)?;
        a.add(edx, 100)?;
        Ok(vec![table, c0, c1, c2, default])
    })
}

/// Two-level switch: a byte table selects the dword table entry.
///   cmp ecx, 7; ja default; movzx eax, byte [ecx + btable]
///   jmp [eax*4 + table]; table: c0, c1, c2; btable: 0 1 2 1 0 2 2 1
fn byte_switch_code() -> Vec<u8> {
    assemble(|a, end, ips| {
        let mut table = a.create_label();
        let mut btable = a.create_label();
        let mut c0 = a.create_label();
        let mut c1 = a.create_label();
        let mut c2 = a.create_label();
        let mut default = a.create_label();
        a.cmp(ecx, 7)?;
        a.ja(default)?;
        a.movzx(eax, byte_ptr(ecx + ips[1] as i32))?;
        a.jmp(dword_ptr(eax * 4 + ips[0] as i32))?;
        a.set_label(&mut table)?;
        a.dd(&[ips[2] as u32, ips[3] as u32, ips[4] as u32])?;
        a.set_label(&mut btable)?;
        a.db(&[0, 1, 2, 1, 0, 2, 2, 1])?;
        for (l, k) in [(&mut c0, 1), (&mut c1, 2), (&mut c2, 3)] {
            a.set_label(l)?;
            a.add(edx, k)?;
            a.jmp(end)?;
        }
        a.set_label(&mut default)?;
        a.add(edx, 100)?;
        Ok(vec![table, btable, c0, c1, c2, default])
    })
}

#[test]
fn in_snippet_switch_tables() {
    require_native!();
    let mut cases = Vec::new();
    let code = switch_code();
    for x in [0, 1, 2, 3, 4, 5, 0x8000_0000, 0xFFFF_FFFF] {
        let mut c = case_from_bytes(&format!("switch eax={x:#x}"), code.clone());
        c.init.regs[EAX] = x;
        c.flags_mask = STATUS_FLAGS;
        cases.push(c);
    }
    let code = byte_switch_code();
    for x in [0, 1, 2, 3, 4, 5, 6, 7, 8, 0xFFFF_FFFF] {
        let mut c = case_from_bytes(&format!("byte switch ecx={x:#x}"), code.clone());
        c.init.regs[ECX] = x;
        c.flags_mask = STATUS_FLAGS;
        cases.push(c);
    }
    check("switch", &cases);
}

// ---- ret -----------------------------------------------------------------------------

#[test]
fn ret_and_ret_n_pop_the_return_address() {
    require_native!();
    // push <end>; ret [n]: natively returns to the snippet end.
    let mut cases = Vec::new();
    for n in [0u16, 4, 8, 0x100] {
        let code = assemble(|a, end, _| {
            a.push(end as i32)?;
            match n {
                0 => a.ret()?,
                _ => a.ret_1(n as i32)?,
            }
            Ok(vec![])
        });
        cases.push(case_from_bytes(&format!("push end; ret {n}"), code));
    }
    check("ret", &cases);
}
