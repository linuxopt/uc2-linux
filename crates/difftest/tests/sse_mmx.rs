//! Differential tests of the SSE1 and MMX lifting (Task 14).
//!
//! SSE inputs are set in the initial XMM registers (XMM1 = destination,
//! XMM2 = source) and copied to the memory operand at `[ebx+M]` (16-byte
//! aligned). Packed cases put four input pairs in the four lanes; scalar
//! cases use one pair. MXCSR starts with no flags set, so the result MXCSR
//! compares the exception flags the case raised (R40). MMX inputs are set
//! in the initial FXSAVE image's ST slots (MMp = physical register p,
//! R39), or loaded by the snippet; MMX results are compared as ST(i), FTW
//! and TOP. Every comparison is bit-exact.

use difftest::{Case, DATA, Mismatch, case_from_asm, native_available, run_cases};
use iced_x86::IcedError;
use iced_x86::code_asm::*;

macro_rules! require_native {
    () => {
        if let Err(why) = native_available() {
            eprintln!("skipping: {why}");
            return;
        }
    };
}

/// EBX: the case's data area; `M` the (aligned) memory operand, `OUT`
/// stores.
const X: u32 = DATA + 0x8000;
const M: i32 = 0x40;
const OUT: i32 = 0x80;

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

/// Every case faults on both sides: natively with SIGSEGV (#GP), lifted in
/// the fault check's `uc2_unimpl` (SIGABRT), so the only mismatch per case
/// is that status. The lifter must not have left an instruction
/// unimplemented (that would abort too).
fn check_faults(family: &str, cases: Vec<Case>) {
    let cases: Vec<Case> = cases
        .into_iter()
        .map(|c| Case {
            expect_fault: true,
            ..c
        })
        .collect();
    let m = run_cases(&cases);
    eprintln!("{family}: {} fault cases", cases.len());
    assert_eq!(m.len(), cases.len(), "{family}: {m:#?}");
    for (c, x) in cases.iter().zip(&m) {
        let ok = |x: &Mismatch| {
            x.case == c.name
                && x.field == "status"
                && x.native.contains("SIGSEGV")
                && x.lifted.contains("SIGABRT")
                && !x.lifted.contains("lifter emitted uc2_unimpl")
        };
        assert!(ok(x), "{family}: {x:#?}");
    }
}

// ---- inputs ---------------------------------------------------------------------

const QNAN: u32 = 0x7FC0_1234;
const NQNAN: u32 = 0xFFC0_5678;
const SNAN: u32 = 0x7FA0_5678;
const NSNAN: u32 = 0xFF80_0001;

/// f32 inputs: ±0, ±1, halves (rounding), denormals, FLT_MIN/MAX, ±inf,
/// QNaNs and SNaNs of both signs, and the int32 conversion boundaries.
fn f32_set() -> Vec<u32> {
    let mut v: Vec<u32> = [
        0.0f32,
        -0.0,
        1.0,
        -1.0,
        0.5,
        -0.5,
        1.5,
        2.5,
        -2.5,
        3.0,
        std::f32::consts::PI,
        1e-40,
        -1e-40,
        f32::MIN_POSITIVE,
        f32::MAX,
        -f32::MAX,
        1e30,
        f32::INFINITY,
        f32::NEG_INFINITY,
        2147483648.0,
        -2147483648.0,
        2147483520.0,
        -2147483904.0,
        1e10,
    ]
    .iter()
    .map(|f| f.to_bits())
    .collect();
    v.extend([1, 0x8000_0001, QNAN, NQNAN, SNAN, NSNAN]);
    v
}

/// A smaller set for the MXCSR mode sweeps.
fn f32_small() -> Vec<u32> {
    [
        0.0f32,
        -0.0,
        1.0,
        -2.5,
        std::f32::consts::PI,
        1e-40,
        f32::MIN_POSITIVE,
        f32::MAX,
        f32::INFINITY,
        2147483648.0,
    ]
    .iter()
    .map(|f| f.to_bits())
    .chain([QNAN, SNAN])
    .collect()
}

fn pairs(v: &[u32]) -> Vec<(u32, u32)> {
    v.iter()
        .flat_map(|&a| v.iter().map(move |&b| (a, b)))
        .collect()
}

fn lanes(v: [u32; 4]) -> u128 {
    v.iter()
        .enumerate()
        .fold(0, |x, (k, &l)| x | (l as u128) << (32 * k))
}

/// Pairs packed four to a case: (XMM1, XMM2), padded with (1, 1).
fn packed(p: &[(u32, u32)]) -> Vec<(u128, u128)> {
    let one = 1.0f32.to_bits();
    p.chunks(4)
        .map(|chunk| {
            let mut a = [one; 4];
            let mut b = [one; 4];
            for (k, &(x, y)) in chunk.iter().enumerate() {
                a[k] = x;
                b[k] = y;
            }
            (lanes(a), lanes(b))
        })
        .collect()
}

/// Scalar pairs: lane 0 from the pair, lanes 1-3 distinct values.
fn scalar(p: &[(u32, u32)]) -> Vec<(u128, u128)> {
    p.iter()
        .map(|&(a, b)| {
            (
                lanes([a, 0x3F80_0001, SNAN, 0xDEAD_BEEF]),
                lanes([b, 0x4000_0000, QNAN, 0x1234_5678]),
            )
        })
        .collect()
}

const MXCSR: u32 = 0x1F80;

/// MXCSR configurations: default, FTZ, DAZ, both, and the other rounding
/// modes.
fn mxcsr_modes() -> Vec<(&'static str, u32)> {
    vec![
        ("near", MXCSR),
        ("ftz", MXCSR | 0x8000),
        ("daz", MXCSR | 0x40),
        ("ftz+daz", MXCSR | 0x8040),
        ("down", MXCSR | 0x2000),
        ("up", MXCSR | 0x4000),
        ("zero", MXCSR | 0x6000),
    ]
}

/// The four rounding modes, each also with FTZ and DAZ.
fn rounding_modes() -> Vec<(String, u32)> {
    let mut v = Vec::new();
    for (rn, rc) in [("near", 0u32), ("down", 1), ("up", 2), ("zero", 3)] {
        v.push((rn.to_string(), MXCSR | rc << 13));
        v.push((format!("{rn}+ftz+daz"), MXCSR | rc << 13 | 0x8040));
    }
    v
}

/// A case with XMM1 = `x1`, XMM2 = `x2`, `[ebx+M]` = `x2` and the MXCSR.
fn sse_case(
    name: &str,
    mxcsr: u32,
    x1: u128,
    x2: u128,
    f: impl FnOnce(&mut CodeAssembler) -> Result<(), IcedError>,
) -> Case {
    let mut c = case_from_asm(name, f);
    c.init.set_mxcsr(mxcsr);
    c.init.set_xmm(1, x1);
    c.init.set_xmm(2, x2);
    c.mem = vec![(X + M as u32, x2.to_le_bytes().to_vec())];
    c
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Form {
    Reg,
    Mem,
}

const FORMS: [Form; 2] = [Form::Reg, Form::Mem];

/// `op xmm1, xmm2` or `op xmm1, [ebx+M]` for the named instruction.
macro_rules! xmm_op {
    ($a:expr, $name:expr, $form:expr, $mem:expr; $($m:ident),* $(,)?) => {
        match $name {
            $(stringify!($m) => match $form {
                Form::Reg => $a.$m(xmm1, xmm2),
                Form::Mem => $a.$m(xmm1, $mem),
            },)*
            other => panic!("no such op {other}"),
        }
    };
}

fn emit_ps(a: &mut CodeAssembler, op: &str, form: Form) -> Result<(), IcedError> {
    let m = xmmword_ptr(ebx + M);
    xmm_op!(a, op, form, m; addps, subps, mulps, divps, maxps, minps, sqrtps, rcpps, rsqrtps,
        andps, andnps, orps, xorps, unpcklps, unpckhps)
}

fn emit_ss(a: &mut CodeAssembler, op: &str, form: Form) -> Result<(), IcedError> {
    let m = dword_ptr(ebx + M);
    xmm_op!(a, op, form, m; addss, subss, mulss, divss, maxss, minss, sqrtss, rcpss, rsqrtss,
        comiss, ucomiss)
}

// ---- SSE arithmetic -------------------------------------------------------------

const PS_ARITH: [&str; 6] = ["addps", "subps", "mulps", "divps", "maxps", "minps"];
const SS_ARITH: [&str; 6] = ["addss", "subss", "mulss", "divss", "maxss", "minss"];

#[test]
fn packed_arithmetic_matches() {
    require_native!();
    let all = packed(&pairs(&f32_set()));
    let mut cases = Vec::new();
    for op in PS_ARITH {
        for form in FORMS {
            for (mn, mx) in mxcsr_modes() {
                for (k, &(a, b)) in all.iter().enumerate() {
                    let name = format!("{op} {form:?} {mn} #{k}");
                    cases.push(sse_case(&name, mx, a, b, |c| emit_ps(c, op, form)));
                }
            }
        }
    }
    check("packed arithmetic", &cases);
}

#[test]
fn scalar_arithmetic_matches() {
    require_native!();
    let mut cases = Vec::new();
    // Every pair (each pair's own flags) in the default mode, both forms.
    for op in SS_ARITH {
        for form in FORMS {
            for (k, &(a, b)) in scalar(&pairs(&f32_set())).iter().enumerate() {
                let name = format!("{op} {form:?} #{k}");
                cases.push(sse_case(&name, MXCSR, a, b, |c| emit_ss(c, op, form)));
            }
        }
    }
    // The other modes on the smaller set.
    for op in SS_ARITH {
        for (mn, mx) in mxcsr_modes().into_iter().skip(1) {
            for (k, &(a, b)) in scalar(&pairs(&f32_small())).iter().enumerate() {
                let name = format!("{op} {mn} #{k}");
                cases.push(sse_case(&name, mx, a, b, |c| emit_ss(c, op, Form::Reg)));
            }
        }
    }
    // Same register as both operands.
    for op in SS_ARITH.iter().chain(&PS_ARITH) {
        for (k, &(a, b)) in packed(&pairs(&f32_small())).iter().enumerate() {
            let name = format!("{op} xmm1, xmm1 #{k}");
            cases.push(sse_case(&name, MXCSR, a, b, |c| {
                // `Form::Mem` with xmm1 as the "memory" operand.
                xmm_op!(c, *op, Form::Mem, xmm1; addss, subss, mulss, divss, maxss, minss,
                    addps, subps, mulps, divps, maxps, minps)
            }));
        }
    }
    check("scalar arithmetic", &cases);
}

#[test]
fn sqrt_rcp_rsqrt_match() {
    require_native!();
    let vals = f32_set();
    let mut cases = Vec::new();
    for op in ["sqrtps", "rcpps", "rsqrtps"] {
        for form in FORMS {
            for (mn, mx) in mxcsr_modes() {
                // Source lanes: the inputs; destination lanes: noise.
                let src: Vec<(u32, u32)> = vals.iter().map(|&v| (0x4040_0000, v)).collect();
                for (k, &(a, b)) in packed(&src).iter().enumerate() {
                    let name = format!("{op} {form:?} {mn} #{k}");
                    cases.push(sse_case(&name, mx, a, b, |c| emit_ps(c, op, form)));
                }
            }
        }
    }
    for op in ["sqrtss", "rcpss", "rsqrtss"] {
        for form in FORMS {
            for (mn, mx) in mxcsr_modes() {
                let src: Vec<(u32, u32)> = vals.iter().map(|&v| (0x4040_0000, v)).collect();
                for (k, &(a, b)) in scalar(&src).iter().enumerate() {
                    let name = format!("{op} {form:?} {mn} #{k}");
                    cases.push(sse_case(&name, mx, a, b, |c| emit_ss(c, op, form)));
                }
            }
        }
    }
    check("sqrt/rcp/rsqrt", &cases);
}

#[test]
fn compares_match() {
    require_native!();
    let all = pairs(&f32_set());
    let mut cases = Vec::new();
    for imm in 0..8u32 {
        for form in FORMS {
            for (k, &(a, b)) in packed(&all).iter().enumerate() {
                let name = format!("cmpps {imm} {form:?} #{k}");
                cases.push(sse_case(&name, MXCSR, a, b, |c| match form {
                    Form::Reg => c.cmpps(xmm1, xmm2, imm),
                    Form::Mem => c.cmpps(xmm1, xmmword_ptr(ebx + M), imm),
                }));
            }
            for (k, &(a, b)) in scalar(&all).iter().enumerate() {
                let name = format!("cmpss {imm} {form:?} #{k}");
                cases.push(sse_case(&name, MXCSR, a, b, |c| match form {
                    Form::Reg => c.cmpss(xmm1, xmm2, imm),
                    Form::Mem => c.cmpss(xmm1, dword_ptr(ebx + M), imm),
                }));
            }
        }
    }
    // DAZ: a denormal compares as zero.
    for (k, &(a, b)) in packed(&pairs(&f32_small())).iter().enumerate() {
        let name = format!("cmpps 2 daz #{k}");
        cases.push(sse_case(&name, MXCSR | 0x40, a, b, |c| {
            c.cmpps(xmm1, xmm2, 2u32)
        }));
    }
    // imm8 bits 3-7 are ignored by the legacy encoding.
    for (k, &(a, b)) in packed(&pairs(&f32_small())).iter().enumerate() {
        let name = format!("cmpps 0x0d #{k}");
        cases.push(sse_case(&name, MXCSR, a, b, |c| {
            c.cmpps(xmm1, xmm2, 0x0Du32)
        }));
    }
    for op in ["comiss", "ucomiss"] {
        for form in FORMS {
            for (k, &(a, b)) in scalar(&all).iter().enumerate() {
                let name = format!("{op} {form:?} #{k}");
                cases.push(sse_case(&name, MXCSR, a, b, |c| emit_ss(c, op, form)));
            }
        }
        for (k, &(a, b)) in scalar(&pairs(&f32_small())).iter().enumerate() {
            let name = format!("{op} daz #{k}");
            cases.push(sse_case(&name, MXCSR | 0x40, a, b, |c| {
                emit_ss(c, op, Form::Reg)
            }));
        }
    }
    // comiss feeding a branch (only some flags live).
    for (k, &(a, b)) in scalar(&pairs(&f32_small())).iter().enumerate() {
        let name = format!("comiss; seta #{k}");
        cases.push(sse_case(&name, MXCSR, a, b, |c| {
            c.comiss(xmm1, xmm2)?;
            c.seta(al)?;
            c.setp(ah)
        }));
    }
    check("compares", &cases);
}

// ---- logic, shuffles and moves --------------------------------------------------

#[test]
fn logic_and_shuffles_match() {
    require_native!();
    let all = packed(&pairs(&f32_small()));
    let mut cases = Vec::new();
    for op in ["andps", "andnps", "orps", "xorps", "unpcklps", "unpckhps"] {
        for form in FORMS {
            for (k, &(a, b)) in all.iter().enumerate() {
                let name = format!("{op} {form:?} #{k}");
                cases.push(sse_case(&name, MXCSR, a, b, |c| emit_ps(c, op, form)));
            }
        }
        let (a, b) = all[3];
        let name = format!("{op} xmm1, xmm1");
        cases.push(sse_case(
            &name,
            MXCSR,
            a,
            b,
            |c| xmm_op!(c, op, Form::Mem, xmm1; andps, andnps, orps, xorps, unpcklps, unpckhps),
        ));
    }
    for imm in [0x00u32, 0x1B, 0xE4, 0x4E, 0xB1, 0xFF, 0x93, 0x39] {
        for form in FORMS {
            for (k, &(a, b)) in all.iter().take(6).enumerate() {
                let name = format!("shufps {imm:#x} {form:?} #{k}");
                cases.push(sse_case(&name, MXCSR, a, b, |c| match form {
                    Form::Reg => c.shufps(xmm1, xmm2, imm),
                    Form::Mem => c.shufps(xmm1, xmmword_ptr(ebx + M), imm),
                }));
            }
        }
        let (a, b) = all[5];
        let name = format!("shufps xmm1, xmm1, {imm:#x}");
        cases.push(sse_case(&name, MXCSR, a, b, |c| c.shufps(xmm1, xmm1, imm)));
    }
    check("logic and shuffles", &cases);
}

#[test]
fn moves_match() {
    require_native!();
    // SNaN lanes check that moves never touch the bits.
    let vals = [
        (
            lanes([SNAN, NQNAN, 1, 0x8000_0000]),
            lanes([NSNAN, QNAN, 0x007F_FFFF, 0xFFFF_FFFF]),
        ),
        (
            lanes([0x3F80_0000, 0xC000_0000, 0x4049_0FDB, 0]),
            lanes([0x1111_1111, 0x2222_2222, 0x3333_3333, 0x4444_4444]),
        ),
    ];
    let mut cases = Vec::new();
    type Snip = fn(&mut CodeAssembler) -> Result<(), IcedError>;
    let snips: Vec<(&str, Snip)> = vec![
        ("movaps x,x", |c| c.movaps(xmm1, xmm2)),
        ("movaps x,m", |c| c.movaps(xmm1, xmmword_ptr(ebx + M))),
        ("movaps m,x", |c| c.movaps(xmmword_ptr(ebx + OUT), xmm1)),
        ("movups x,x", |c| c.movups(xmm1, xmm2)),
        ("movups x,m", |c| c.movups(xmm1, xmmword_ptr(ebx + M))),
        ("movups x,m+4", |c| c.movups(xmm1, xmmword_ptr(ebx + M + 4))),
        ("movups m,x", |c| c.movups(xmmword_ptr(ebx + OUT), xmm1)),
        ("movups m+3,x", |c| {
            c.movups(xmmword_ptr(ebx + OUT + 3), xmm1)
        }),
        ("movntps m,x", |c| c.movntps(xmmword_ptr(ebx + OUT), xmm2)),
        ("movss x,x", |c| c.movss(xmm1, xmm2)),
        ("movss x,m", |c| c.movss(xmm1, dword_ptr(ebx + M))),
        ("movss x,m+2", |c| c.movss(xmm1, dword_ptr(ebx + M + 2))),
        ("movss m,x", |c| c.movss(dword_ptr(ebx + OUT + 1), xmm1)),
        ("movlps x,m", |c| c.movlps(xmm1, qword_ptr(ebx + M + 4))),
        ("movlps m,x", |c| c.movlps(qword_ptr(ebx + OUT + 2), xmm1)),
        ("movhps x,m", |c| c.movhps(xmm1, qword_ptr(ebx + M + 8))),
        ("movhps m,x", |c| c.movhps(qword_ptr(ebx + OUT + 5), xmm1)),
        ("movlhps", |c| c.movlhps(xmm1, xmm2)),
        ("movhlps", |c| c.movhlps(xmm1, xmm2)),
        ("movlhps same", |c| c.movlhps(xmm1, xmm1)),
        ("movhlps same", |c| c.movhlps(xmm2, xmm2)),
        ("movmskps eax, xmm1", |c| c.movmskps(eax, xmm1)),
        ("movmskps esi, xmm2", |c| c.movmskps(esi, xmm2)),
        ("movaps chain", |c| {
            c.movaps(xmm3, xmm1)?;
            c.movaps(xmm1, xmm2)?;
            c.movaps(xmm2, xmm3)?;
            c.movaps(xmmword_ptr(ebx + OUT + 16), xmm2)
        }),
    ];
    for (k, &(a, b)) in vals.iter().enumerate() {
        for (n, f) in &snips {
            cases.push(sse_case(&format!("{n} #{k}"), MXCSR, a, b, *f));
        }
    }
    // With DAZ/FTZ on, moves still keep denormals.
    let (a, b) = vals[0];
    for (n, f) in &snips {
        cases.push(sse_case(&format!("{n} ftz+daz"), MXCSR | 0x8040, a, b, *f));
    }
    check("moves", &cases);
}

#[test]
fn misaligned_m128_faults() {
    require_native!();
    let (a, b) = (lanes([1, 2, 3, 4]), lanes([5, 6, 7, 8]));
    type Snip = fn(&mut CodeAssembler) -> Result<(), IcedError>;
    let snips: Vec<(&str, Snip)> = vec![
        ("movaps x,m+4", |c| c.movaps(xmm1, xmmword_ptr(ebx + M + 4))),
        ("movaps m+8,x", |c| {
            c.movaps(xmmword_ptr(ebx + OUT + 8), xmm1)
        }),
        ("movntps m+1,x", |c| {
            c.movntps(xmmword_ptr(ebx + OUT + 1), xmm1)
        }),
        ("addps x,m+4", |c| c.addps(xmm1, xmmword_ptr(ebx + M + 4))),
        ("andps x,m+2", |c| c.andps(xmm1, xmmword_ptr(ebx + M + 2))),
        ("cmpps x,m+8", |c| {
            c.cmpps(xmm1, xmmword_ptr(ebx + M + 8), 1u32)
        }),
        ("shufps x,m+12", |c| {
            c.shufps(xmm1, xmmword_ptr(ebx + M + 12), 0x1Bu32)
        }),
        ("sqrtps x,m+4", |c| c.sqrtps(xmm1, xmmword_ptr(ebx + M + 4))),
        ("unpcklps x,m+4", |c| {
            c.unpcklps(xmm1, xmmword_ptr(ebx + M + 4))
        }),
    ];
    let cases = snips
        .iter()
        .map(|(n, f)| sse_case(n, MXCSR, a, b, *f))
        .collect();
    check_faults("misaligned m128", cases);
}

// ---- conversions ----------------------------------------------------------------

const I32S: [i32; 10] = [
    0,
    1,
    -1,
    3,
    i32::MAX,
    i32::MIN,
    16_777_217,
    -16_777_219,
    123_456_789,
    -2_147_483_520,
];

#[test]
fn conversions_match() {
    require_native!();
    let vals = f32_set();
    let mut cases = Vec::new();
    for (mn, mx) in rounding_modes() {
        // cvtss2si / cvttss2si r32, xmm / m32.
        for (k, &v) in vals.iter().enumerate() {
            let (a, b) = (lanes([v, SNAN, 0, 0]), lanes([v, NSNAN, 1, 2]));
            cases.push(sse_case(&format!("cvtss2si r {mn} #{k}"), mx, a, b, |c| {
                c.cvtss2si(eax, xmm1)
            }));
            cases.push(sse_case(&format!("cvtss2si m {mn} #{k}"), mx, a, b, |c| {
                c.cvtss2si(edx, dword_ptr(ebx + M))
            }));
            cases.push(sse_case(&format!("cvttss2si r {mn} #{k}"), mx, a, b, |c| {
                c.cvttss2si(ecx, xmm1)
            }));
            cases.push(sse_case(&format!("cvttss2si m {mn} #{k}"), mx, a, b, |c| {
                c.cvttss2si(esi, dword_ptr(ebx + M))
            }));
        }
        // cvtps2pi / cvttps2pi mm, xmm / m64 (lanes 2-3 are SNaNs: not
        // converted).
        for (k, &(x, y)) in pairs(&vals).iter().enumerate().step_by(7) {
            let (a, b) = (lanes([x, y, SNAN, NSNAN]), lanes([y, x, SNAN, QNAN]));
            cases.push(sse_case(&format!("cvtps2pi r {mn} #{k}"), mx, a, b, |c| {
                c.cvtps2pi(mm3, xmm1)
            }));
            cases.push(sse_case(&format!("cvtps2pi m {mn} #{k}"), mx, a, b, |c| {
                c.cvtps2pi(mm0, qword_ptr(ebx + M))
            }));
            cases.push(sse_case(&format!("cvttps2pi r {mn} #{k}"), mx, a, b, |c| {
                c.cvttps2pi(mm7, xmm1)
            }));
            cases.push(sse_case(&format!("cvttps2pi m {mn} #{k}"), mx, a, b, |c| {
                c.cvttps2pi(mm1, qword_ptr(ebx + M))
            }));
        }
        // cvtsi2ss xmm, r32 / m32; cvtpi2ps xmm, mm / m64.
        for (k, &v) in I32S.iter().enumerate() {
            let w = I32S[(k + 3) % I32S.len()];
            let q = (v as u32 as u128) | (w as u32 as u128) << 32;
            let (a, b) = (lanes([SNAN, NSNAN, QNAN, 7]), q);
            let mut c1 = sse_case(&format!("cvtsi2ss r {mn} #{k}"), mx, a, b, |c| {
                c.cvtsi2ss(xmm1, edi)
            });
            c1.init.regs[7] = v as u32;
            cases.push(c1);
            cases.push(sse_case(&format!("cvtsi2ss m {mn} #{k}"), mx, a, b, |c| {
                c.cvtsi2ss(xmm1, dword_ptr(ebx + M))
            }));
            cases.push(sse_case(&format!("cvtpi2ps m {mn} #{k}"), mx, a, b, |c| {
                c.cvtpi2ps(xmm1, qword_ptr(ebx + M))
            }));
            let mut c2 = sse_case(&format!("cvtpi2ps r {mn} #{k}"), mx, a, b, |c| {
                c.cvtpi2ps(xmm1, mm5)
            });
            set_mm(&mut c2, 5, q as u64);
            cases.push(c2);
        }
    }
    check("conversions", &cases);
}

// ---- MXCSR ----------------------------------------------------------------------

#[test]
fn mxcsr_load_store_and_flags_match() {
    require_native!();
    let mut cases = Vec::new();
    let one = 1.0f32.to_bits();
    let (zero, tiny, big) = (0u32, 1e-40f32.to_bits(), f32::MAX.to_bits());
    // (name, xmm1 lane 0, xmm2 lane 0, op): exercises each flag.
    type Snip = fn(&mut CodeAssembler) -> Result<(), IcedError>;
    let raises: Vec<(&str, u32, u32, Snip)> = vec![
        ("none", one, one, |c| c.addss(xmm1, xmm2)),
        ("ZE", one, zero, |c| c.divss(xmm1, xmm2)),
        ("IE", zero, zero, |c| c.divss(xmm1, xmm2)),
        ("IE snan", one, SNAN, |c| c.addss(xmm1, xmm2)),
        ("DE", one, tiny, |c| c.addss(xmm1, xmm2)),
        ("OE+PE", big, big, |c| c.mulss(xmm1, xmm2)),
        ("UE+PE", tiny, tiny, |c| c.mulss(xmm1, xmm2)),
        ("PE", one, 0x4040_0000, |c| c.divss(xmm1, xmm2)),
        ("cvt IE", 0x7F80_0000, one, |c| c.cvtss2si(eax, xmm1)),
    ];
    for (n, a, b, f) in &raises {
        for (mn, mx) in mxcsr_modes() {
            // Flags in the result MXCSR, and stored by stmxcsr.
            let (x1, x2) = (lanes([*a, 0, 0, 0]), lanes([*b, 0, 0, 0]));
            cases.push(sse_case(&format!("{n} {mn}; stmxcsr"), mx, x1, x2, |c| {
                f(c)?;
                c.stmxcsr(dword_ptr(ebx + OUT))
            }));
            // Flags already set stay set.
            cases.push(sse_case(
                &format!("{n} {mn} sticky"),
                mx | 0x3F,
                x1,
                x2,
                |c| {
                    f(c)?;
                    c.stmxcsr(dword_ptr(ebx + OUT + 4))
                },
            ));
        }
    }
    // ldmxcsr each mode (and flags) from memory, then arithmetic: the mode
    // applies to the following instruction.
    let p = packed(&pairs(&f32_small()));
    for (mn, mx) in mxcsr_modes() {
        for flags in [0u32, 0x21, 0x3F] {
            for (k, &(a, b)) in p.iter().enumerate().filter(|(k, _)| k % 5 == 0) {
                let mut c = sse_case(&format!("ldmxcsr {mn}|{flags:#x} #{k}"), MXCSR, a, b, |c| {
                    c.ldmxcsr(dword_ptr(ebx + OUT))?;
                    c.mulps(xmm1, xmm2)?;
                    c.addps(xmm1, xmm2)?;
                    c.stmxcsr(dword_ptr(ebx + OUT + 4))
                });
                c.mem
                    .push((X + OUT as u32, (mx | flags).to_le_bytes().to_vec()));
                cases.push(c);
            }
        }
    }
    // ldmxcsr back and forth inside one case.
    let (a, b) = p[7];
    let mut c = sse_case("ldmxcsr twice", MXCSR, a, b, |c| {
        c.ldmxcsr(dword_ptr(ebx + OUT))?;
        c.mulps(xmm1, xmm2)?;
        c.ldmxcsr(dword_ptr(ebx + OUT + 4))?;
        c.mulps(xmm1, xmm2)?;
        c.cvtss2si(eax, xmm1)
    });
    c.mem.push((
        X + OUT as u32,
        (MXCSR | 0x8040 | 0x6000).to_le_bytes().to_vec(),
    ));
    c.mem
        .push((X + OUT as u32 + 4, (MXCSR | 0x2000).to_le_bytes().to_vec()));
    cases.push(c);
    check("mxcsr", &cases);
}

#[test]
fn ldmxcsr_reserved_bits_fault() {
    require_native!();
    let mut cases = Vec::new();
    for v in [0x0001_1F80u32, 0x8000_1F80, 0xFFFF_FFFF] {
        let mut c = sse_case(&format!("ldmxcsr {v:#x}"), MXCSR, 0, 0, |c| {
            c.ldmxcsr(dword_ptr(ebx + OUT))
        });
        c.mem.push((X + OUT as u32, v.to_le_bytes().to_vec()));
        cases.push(c);
    }
    check_faults("ldmxcsr reserved", cases);
}

/// Bit 17 (AMD's MM, misaligned exception mask) loads on the host but is
/// reserved on the P3: the lifted ldmxcsr raises #GP (documented
/// divergence from the host, in the P3's favour).
#[test]
fn ldmxcsr_bit17_follows_the_p3() {
    require_native!();
    let mut c = sse_case("ldmxcsr 0x21f80", MXCSR, 0, 0, |c| {
        c.ldmxcsr(dword_ptr(ebx + OUT))
    });
    c.mem
        .push((X + OUT as u32, 0x0002_1F80u32.to_le_bytes().to_vec()));
    let m = run_cases(&[c]);
    assert_eq!(m.len(), 1, "{m:#?}");
    assert_eq!(m[0].field, "status");
    assert_eq!(m[0].native, "ok");
    assert!(m[0].lifted.contains("SIGABRT"), "{:#?}", m[0]);
    assert!(!m[0].lifted.contains("lifter emitted"), "{:#?}", m[0]);
}

#[test]
fn prefetch_and_sfence_are_no_ops() {
    require_native!();
    let mut cases = Vec::new();
    type Snip = fn(&mut CodeAssembler) -> Result<(), IcedError>;
    let snips: Vec<(&str, Snip)> = vec![
        ("prefetchnta", |c| c.prefetchnta(byte_ptr(ebx + M))),
        ("prefetcht0", |c| c.prefetcht0(byte_ptr(ebx + M))),
        ("prefetcht1", |c| c.prefetcht1(byte_ptr(ebx + 3))),
        ("prefetcht2", |c| c.prefetcht2(byte_ptr(ebx + M))),
        // An unmapped address does not fault.
        ("prefetchnta [0]", |c| c.prefetchnta(byte_ptr(0u32))),
        ("prefetcht0 [-16]", |c| {
            c.prefetcht0(byte_ptr(0xFFFF_FFF0u32))
        }),
        ("sfence", |c| {
            c.movntps(xmmword_ptr(ebx + OUT), xmm1)?;
            c.sfence()
        }),
    ];
    for (n, f) in &snips {
        cases.push(sse_case(n, MXCSR, 1, 2, *f));
    }
    check("prefetch/sfence", &cases);
}

// ---- MMX ------------------------------------------------------------------------

/// MMp := v in the initial image (physical register p; TOP from the image).
fn set_mm(c: &mut Case, p: usize, v: u64) {
    let top = c.init.ftop() as usize;
    let mut b = [0u8; 10];
    b[..8].copy_from_slice(&v.to_le_bytes());
    // Exponent bytes as an x87 value would have them: MMX reads ignore them.
    b[8..].copy_from_slice(&(0x4000u16 + p as u16).to_le_bytes());
    c.init.set_st((p + 8 - top) & 7, b);
}

const Q: [u64; 14] = [
    0,
    u64::MAX,
    0x8000_0000_8000_0000,
    0x7FFF_7FFF_7FFF_7FFF,
    0x8000_8000_8000_8000,
    0x0001_0002_0003_0004,
    0x7F80_FF01_0080_7FFF,
    0x0123_4567_89AB_CDEF,
    0xFEDC_BA98_7654_3210,
    0x00FF_00FF_FF00_FF00,
    0x8000_0000_0000_0000,
    0x7FFF_FFFF_FFFF_FFFF,
    0x7F7F_8080_0101_FEFE,
    0xC350_3039_FFFF_8001,
];

/// A case with MM1 = `a`, MM2 = `b`, `[ebx+M]` = `b`, starting from the
/// x87 state `top`/`ftw`.
fn mmx_case(
    name: &str,
    a: u64,
    b: u64,
    top: u32,
    ftw: u8,
    f: impl FnOnce(&mut CodeAssembler) -> Result<(), IcedError>,
) -> Case {
    let mut c = case_from_asm(name, f);
    c.init.set_fsw((top as u16) << 11);
    c.init.set_ftw(ftw);
    for p in 0..8 {
        set_mm(
            &mut c,
            p,
            0x1111_1111_1111_1111u64.wrapping_mul(p as u64 + 1),
        );
    }
    set_mm(&mut c, 1, a);
    set_mm(&mut c, 2, b);
    let mut mem = b.to_le_bytes().to_vec();
    mem.extend_from_slice(&a.to_le_bytes());
    c.mem = vec![(X + M as u32, mem)];
    c
}

/// `op mm1, mm2` or `op mm1, [ebx+M]`.
fn emit_mmx(a: &mut CodeAssembler, op: &str, form: Form) -> Result<(), IcedError> {
    macro_rules! mm_op {
        ($($m:ident),* $(,)?) => {
            match op {
                $(stringify!($m) => match form {
                    Form::Reg => a.$m(mm1, mm2),
                    Form::Mem => a.$m(mm1, qword_ptr(ebx + M)),
                },)*
                other => panic!("no such op {other}"),
            }
        };
    }
    mm_op!(
        packsswb, packssdw, packuswb, punpckhbw, punpckhwd, punpckhdq, paddb, paddw, paddd, paddsb,
        paddsw, paddusb, paddusw, psubb, psubw, psubd, psubsb, psubsw, psubusb, psubusw, pmullw,
        pmulhw, pmaddwd, pand, pandn, por, pxor, pcmpeqb, pcmpeqw, pcmpeqd, pcmpgtb, pcmpgtw,
        pcmpgtd, psllw, pslld, psllq, psrlw, psrld, psrlq, psraw, psrad, pminub, pmaxub, pminsw,
        pmaxsw, pavgb, pavgw, psadbw, pmulhuw
    )
}

const MMX_BIN: [&str; 44] = [
    "packsswb",
    "packssdw",
    "packuswb",
    "punpckhbw",
    "punpckhwd",
    "punpckhdq",
    "paddb",
    "paddw",
    "paddd",
    "paddsb",
    "paddsw",
    "paddusb",
    "paddusw",
    "psubb",
    "psubw",
    "psubd",
    "psubsb",
    "psubsw",
    "psubusb",
    "psubusw",
    "pmullw",
    "pmulhw",
    "pmaddwd",
    "pand",
    "pandn",
    "por",
    "pxor",
    "pcmpeqb",
    "pcmpeqw",
    "pcmpeqd",
    "pcmpgtb",
    "pcmpgtw",
    "pcmpgtd",
    "pminub",
    "pmaxub",
    "pminsw",
    "pmaxsw",
    "pavgb",
    "pavgw",
    "psadbw",
    "pmulhuw",
    "psllw",
    "psrlw",
    "psraw",
];

#[test]
fn mmx_binary_ops_match() {
    require_native!();
    let mut cases = Vec::new();
    for op in MMX_BIN {
        for form in FORMS {
            for (ka, &a) in Q.iter().enumerate() {
                for (kb, &b) in Q.iter().enumerate() {
                    let name = format!("{op} {form:?} #{ka}.{kb}");
                    cases.push(mmx_case(&name, a, b, 0, 0, |c| emit_mmx(c, op, form)));
                }
            }
        }
        // Same register; and a non-zero TOP with some registers in use.
        let name = format!("{op} mm1, mm1");
        cases.push(mmx_case(&name, Q[7], Q[8], 0, 0, |c| {
            emit_mmx(c, op, Form::Reg)?;
            emit_mmx_same(c, op)
        }));
        let name = format!("{op} top=5");
        cases.push(mmx_case(&name, Q[13], Q[6], 5, 0xE0, |c| {
            emit_mmx(c, op, Form::Reg)
        }));
    }
    check("mmx binary", &cases);
}

fn emit_mmx_same(a: &mut CodeAssembler, op: &str) -> Result<(), IcedError> {
    match op {
        "pxor" => a.pxor(mm1, mm1),
        "pcmpeqb" => a.pcmpeqb(mm2, mm2),
        "psubw" => a.psubw(mm1, mm1),
        "packsswb" => a.packsswb(mm2, mm2),
        "punpckhbw" => a.punpckhbw(mm1, mm1),
        _ => Ok(()),
    }
}

#[test]
fn mmx_unpack_low_reads_32_bits() {
    require_native!();
    let mut cases = Vec::new();
    for (k, &(a, b)) in [(Q[7], Q[8]), (Q[12], Q[13]), (Q[1], Q[0])]
        .iter()
        .enumerate()
    {
        type Snip = fn(&mut CodeAssembler) -> Result<(), IcedError>;
        let snips: Vec<(&str, Snip)> = vec![
            ("punpcklbw r", |c| c.punpcklbw(mm1, mm2)),
            ("punpcklwd r", |c| c.punpcklwd(mm1, mm2)),
            ("punpckldq r", |c| c.punpckldq(mm1, mm2)),
            // m32 at the end of the stack page's mapped area would show an
            // over-read; here the bytes after it differ from the source.
            ("punpcklbw m", |c| c.punpcklbw(mm1, dword_ptr(ebx + M))),
            ("punpcklwd m", |c| c.punpcklwd(mm1, dword_ptr(ebx + M + 4))),
            ("punpckldq m", |c| c.punpckldq(mm1, dword_ptr(ebx + M + 1))),
        ];
        for (n, f) in &snips {
            cases.push(mmx_case(&format!("{n} #{k}"), a, b, 0, 0, *f));
        }
    }
    check("mmx punpckl", &cases);
}

#[test]
fn mmx_shifts_match() {
    require_native!();
    let mut cases = Vec::new();
    let counts: [u64; 12] = [0, 1, 4, 7, 8, 15, 16, 31, 32, 63, 64, 0x1_0000_0001];
    for (kv, &v) in Q.iter().enumerate().filter(|(k, _)| k % 2 == 1 || *k == 2) {
        for &n in &counts {
            for op in [
                "psllw", "pslld", "psllq", "psrlw", "psrld", "psrlq", "psraw", "psrad",
            ] {
                for form in FORMS {
                    let name = format!("{op} {form:?} #{kv} by {n:#x}");
                    cases.push(mmx_case(&name, v, n, 0, 0, |c| emit_mmx(c, op, form)));
                }
                if n < 256 {
                    let imm = n as u32;
                    let name = format!("{op} imm #{kv} by {n}");
                    cases.push(mmx_case(&name, v, 0, 0, 0, |c| match op {
                        "psllw" => c.psllw(mm1, imm),
                        "pslld" => c.pslld(mm1, imm),
                        "psllq" => c.psllq(mm1, imm),
                        "psrlw" => c.psrlw(mm1, imm),
                        "psrld" => c.psrld(mm1, imm),
                        "psrlq" => c.psrlq(mm1, imm),
                        "psraw" => c.psraw(mm1, imm),
                        _ => c.psrad(mm1, imm),
                    }));
                }
            }
        }
        for imm in [200u32, 255] {
            let name = format!("psraw/psllq imm {imm} #{kv}");
            cases.push(mmx_case(&name, v, 0, 0, 0, |c| {
                c.psraw(mm1, imm)?;
                c.psllq(mm2, imm)
            }));
        }
    }
    check("mmx shifts", &cases);
}

#[test]
fn mmx_moves_and_extensions_match() {
    require_native!();
    let mut cases = Vec::new();
    type Snip = fn(&mut CodeAssembler) -> Result<(), IcedError>;
    let snips: Vec<(&str, Snip)> = vec![
        ("movd mm, r32", |c| c.movd(mm1, esi)),
        ("movd mm, m32", |c| c.movd(mm3, dword_ptr(ebx + M + 4))),
        ("movd r32, mm", |c| c.movd(edi, mm2)),
        ("movd m32, mm", |c| c.movd(dword_ptr(ebx + OUT + 1), mm1)),
        ("movq mm, mm", |c| c.movq(mm0, mm2)),
        ("movq mm, m64", |c| c.movq(mm7, qword_ptr(ebx + M + 3))),
        ("movq m64, mm", |c| c.movq(qword_ptr(ebx + OUT + 6), mm1)),
        ("movq mm1, mm1", |c| c.movq(mm1, mm1)),
        ("movntq m64, mm", |c| c.movntq(qword_ptr(ebx + OUT), mm2)),
        ("pshufw r 0x1b", |c| c.pshufw(mm1, mm2, 0x1Bu32)),
        ("pshufw r 0x00", |c| c.pshufw(mm3, mm2, 0u32)),
        ("pshufw m 0xd8", |c| {
            c.pshufw(mm1, qword_ptr(ebx + M), 0xD8u32)
        }),
        ("pshufw same 0x93", |c| c.pshufw(mm2, mm2, 0x93u32)),
        ("pextrw 0", |c| c.pextrw(eax, mm1, 0u32)),
        ("pextrw 3", |c| c.pextrw(edx, mm2, 3u32)),
        ("pextrw 6", |c| c.pextrw(ecx, mm1, 6u32)),
        ("pinsrw r 1", |c| c.pinsrw(mm1, esi, 1u32)),
        ("pinsrw r 7", |c| c.pinsrw(mm2, eax, 7u32)),
        ("pinsrw m 2", |c| c.pinsrw(mm1, word_ptr(ebx + M + 5), 2u32)),
        ("pmovmskb eax", |c| c.pmovmskb(eax, mm1)),
        ("pmovmskb ebp", |c| c.pmovmskb(ebp, mm2)),
        ("maskmovq", |c| {
            c.lea(edi, dword_ptr(ebx + OUT + 3))?;
            c.maskmovq(mm1, mm2)
        }),
        ("maskmovq zero mask", |c| {
            c.lea(edi, dword_ptr(ebx + OUT))?;
            c.pxor(mm3, mm3)?;
            c.maskmovq(mm1, mm3)
        }),
        ("emms", |c| c.emms()),
        ("paddw; emms", |c| {
            c.paddw(mm1, mm2)?;
            c.emms()
        }),
    ];
    for (k, &(a, b)) in [(Q[7], Q[12]), (Q[13], Q[9]), (Q[2], Q[1])]
        .iter()
        .enumerate()
    {
        for (n, f) in &snips {
            cases.push(mmx_case(&format!("{n} #{k}"), a, b, 0, 0, *f));
            cases.push(mmx_case(&format!("{n} top=3 #{k}"), a, b, 3, 0x38, *f));
        }
    }
    check("mmx moves/extensions", &cases);
}

// ---- MMX <-> x87 aliasing -------------------------------------------------------

/// `[ebx+M]`: an 80-bit value; `[ebx+M+16]`: a 64-bit one.
fn alias_case(name: &str, f: impl FnOnce(&mut CodeAssembler) -> Result<(), IcedError>) -> Case {
    let mut c = case_from_asm(name, f);
    let mut mem = vec![0u8; 32];
    // pi as an 80-bit value.
    mem[..10].copy_from_slice(&[0x35, 0xC2, 0x68, 0x21, 0xA2, 0xDA, 0x0F, 0xC9, 0x00, 0x40]);
    mem[16..24].copy_from_slice(&0x0123_4567_89AB_CDEFu64.to_le_bytes());
    c.mem = vec![(X + M as u32, mem)];
    c
}

#[test]
fn mmx_aliases_the_x87_registers() {
    require_native!();
    let mut cases = Vec::new();
    type Snip = fn(&mut CodeAssembler) -> Result<(), IcedError>;
    let snips: Vec<(&str, Snip)> = vec![
        // fld writes physical register 7: MM7 reads its significand.
        ("fld; movd eax, mm7", |c| {
            c.fld(tword_ptr(ebx + M))?;
            c.movd(eax, mm7)
        }),
        ("fld; movq m64, mm7", |c| {
            c.fld(tword_ptr(ebx + M))?;
            c.movq(qword_ptr(ebx + OUT), mm7)
        }),
        ("fld x8; movq mm0 -> eax", |c| {
            for _ in 0..8 {
                c.fld(tword_ptr(ebx + M))?;
            }
            c.fld1()?; // overflow: no change but flags
            c.movq(mm1, mm0)?;
            c.movd(eax, mm1)
        }),
        ("fld1; fldz; paddd mm6, mm7", |c| {
            c.fld1()?;
            c.fldz()?;
            c.paddd(mm6, mm7)?;
            c.movq(qword_ptr(ebx + OUT), mm6)
        }),
        // MMX writes are visible to x87 as exponent 0xFFFF values.
        ("movq mm0; fnstenv", |c| {
            c.movq(mm0, qword_ptr(ebx + M + 16))?;
            c.fnstenv(ptr(ebx + OUT))
        }),
        ("fld; movq mm3; fnstenv", |c| {
            c.fld(tword_ptr(ebx + M))?;
            c.fld1()?;
            c.movq(mm3, qword_ptr(ebx + M + 16))?;
            c.fnstenv(ptr(ebx + OUT))
        }),
        ("movq mm0; fstp m80", |c| {
            c.movq(mm0, qword_ptr(ebx + M + 16))?;
            c.fstp(tword_ptr(ebx + OUT))
        }),
        ("movq mm1; fstp st0; fstp st0", |c| {
            c.movq(mm1, qword_ptr(ebx + M + 16))?;
            c.fstp(st0)?;
            c.fstp(st0)?;
            c.fnstsw(ax)
        }),
        // Without emms the stack is full: fld overflows.
        ("movq; fld (overflow)", |c| {
            c.movq(mm2, qword_ptr(ebx + M + 16))?;
            c.fld(tword_ptr(ebx + M))?;
            c.fnstsw(ax)
        }),
        // With emms, fld works.
        ("movq; emms; fld", |c| {
            c.movq(mm2, qword_ptr(ebx + M + 16))?;
            c.emms()?;
            c.fld(tword_ptr(ebx + M))?;
            c.fnstsw(ax)
        }),
        ("fld x3; emms; fld", |c| {
            c.fld(tword_ptr(ebx + M))?;
            c.fld1()?;
            c.fldz()?;
            c.emms()?;
            c.fld(tword_ptr(ebx + M))?;
            c.fnstsw(ax)
        }),
        ("movd r32 reads only: fld; movd eax, mm5; fnstsw", |c| {
            c.fld1()?;
            c.movd(eax, mm5)?;
            c.fnstsw(word_ptr(ebx + OUT))
        }),
        // cvtpi2ps with m64 is not an MMX instruction; with mm it is.
        ("fld; cvtpi2ps xmm0, m64", |c| {
            c.fld1()?;
            c.cvtpi2ps(xmm0, qword_ptr(ebx + M + 16))
        }),
        ("fld; cvtpi2ps xmm0, mm7", |c| {
            c.fld1()?;
            c.cvtpi2ps(xmm0, mm7)
        }),
        ("fld; cvtps2pi mm0, m64", |c| {
            c.fld1()?;
            c.cvtps2pi(mm0, qword_ptr(ebx + M + 16))
        }),
        ("fld; pextrw", |c| {
            c.fld(tword_ptr(ebx + M))?;
            c.pextrw(eax, mm7, 3u32)
        }),
        ("fld; pmovmskb", |c| {
            c.fld(tword_ptr(ebx + M))?;
            c.pmovmskb(eax, mm7)
        }),
    ];
    for (n, f) in &snips {
        let mut c = alias_case(n, *f);
        c.mem_ignore.push((X + OUT as u32 + 12, 16));
        cases.push(c);
    }
    check("mmx/x87 aliasing", &cases);
}
