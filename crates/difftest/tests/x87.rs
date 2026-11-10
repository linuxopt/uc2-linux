//! Differential tests of the x87 lifting (Task 13).
//!
//! Inputs are 80-bit values written into the data page and loaded with
//! `fld tbyte [ebx+..]` (EBX = `X`), or set directly in the initial FXSAVE
//! image where `fld` cannot produce the state (full stack, unsupported
//! encodings). Every comparison is bit-exact (`fp_ulps` 0): the lifted code
//! executes the same host x87 instructions with the guest's control word.
//! FSW is compared on every bit but C1 by default; families whose C1 the
//! lifter emulates (loads, compares, fxam, stack faults, fprem, the
//! trigonometric instructions) compare C1 too ([`with_c1`]).

use difftest::{Case, DATA, case_from_asm, native_available, run_cases};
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

/// EBX: the case's data area. Offsets: `A` and `B` 80-bit inputs, `M` the
/// memory operand, `OUT` stores.
const X: u32 = DATA + 0x8000;
const A: i32 = 0;
const B: i32 = 16;
const M: i32 = 32;
const OUT: i32 = 64;

type Ext = [u8; 10];

fn ext(sign: bool, exp: u16, mant: u64) -> Ext {
    let mut v = [0u8; 10];
    v[..8].copy_from_slice(&mant.to_le_bytes());
    v[8..].copy_from_slice(&(exp | if sign { 0x8000 } else { 0 }).to_le_bytes());
    v
}

/// The exact 80-bit value of an f64 (NaN payloads kept).
fn ext_f64(v: f64) -> Ext {
    let b = v.to_bits();
    let sign = b >> 63 != 0;
    let e = ((b >> 52) & 0x7FF) as i32;
    let m = b & ((1 << 52) - 1);
    match e {
        0x7FF => ext(sign, 0x7FFF, 1 << 63 | m << 11),
        0 if m == 0 => ext(sign, 0, 0),
        0 => {
            let lz = m.leading_zeros() as i32;
            ext(sign, (63 - lz - 1074 + 16383) as u16, m << lz)
        }
        _ => ext(sign, (e - 1023 + 16383) as u16, 1 << 63 | m << 11),
    }
}

const PI80: (bool, u16, u64) = (false, 0x4000, 0xC90F_DAA2_2168_C235);
const QNAN64: u64 = 0x7FF8_0000_0000_1234;
const SNAN64: u64 = 0x7FF4_0000_0000_5678;
const QNAN32: u32 = 0x7FC0_1234;
const SNAN32: u32 = 0x7FA0_5678;

fn pi80() -> Ext {
    ext(PI80.0, PI80.1, PI80.2)
}

/// The brief's inputs as 80-bit values, plus an SNaN.
fn f80_set() -> Vec<(&'static str, Ext)> {
    vec![
        ("0", ext_f64(0.0)),
        ("-0", ext_f64(-0.0)),
        ("1", ext_f64(1.0)),
        ("-1", ext_f64(-1.0)),
        ("0.5", ext_f64(0.5)),
        ("3", ext_f64(3.0)),
        ("1e-310", ext_f64(1e-310)),
        ("1e300", ext_f64(1e300)),
        ("inf", ext_f64(f64::INFINITY)),
        ("-inf", ext_f64(f64::NEG_INFINITY)),
        ("qnan", ext_f64(f64::from_bits(QNAN64))),
        ("pi", pi80()),
        ("snan", ext(false, 0x7FFF, 0xA000_0000_0000_5678)),
        // Same significand as qnan, other sign: which NaN wins depends on
        // operand order.
        ("-qnan", ext_f64(-f64::from_bits(QNAN64))),
    ]
}

/// The brief's inputs as f64 bit patterns (1e-310 is an f64 denormal).
fn f64_set() -> Vec<(&'static str, u64)> {
    [
        ("0", 0.0),
        ("-0", -0.0),
        ("1", 1.0),
        ("-1", -1.0),
        ("0.5", 0.5),
        ("3", 3.0),
        ("1e-310", 1e-310),
        ("1e300", 1e300),
        ("inf", f64::INFINITY),
        ("-inf", f64::NEG_INFINITY),
        ("pi", std::f64::consts::PI),
    ]
    .iter()
    .map(|&(n, v)| (n, f64::to_bits(v)))
    .chain([("qnan", QNAN64), ("snan", SNAN64)])
    .collect()
}

/// The f32 analogues: 1e-40 is an f32 denormal, 1e30 a large finite value.
fn f32_set() -> Vec<(&'static str, u32)> {
    [
        ("0", 0.0f32),
        ("-0", -0.0),
        ("1", 1.0),
        ("-1", -1.0),
        ("0.5", 0.5),
        ("3", 3.0),
        ("1e-40", 1e-40),
        ("1e30", 1e30),
        ("inf", f32::INFINITY),
        ("-inf", f32::NEG_INFINITY),
        ("pi", std::f32::consts::PI),
    ]
    .iter()
    .map(|&(n, v)| (n, f32::to_bits(v)))
    .chain([("qnan", QNAN32), ("snan", SNAN32)])
    .collect()
}

const I16: [i16; 8] = [0, 1, -1, 3, -7, 100, i16::MAX, i16::MIN];
const I32: [i32; 8] = [0, 1, -1, 3, -7, 1_000_000, i32::MAX, i32::MIN];
const I64: [i64; 7] = [
    0,
    1,
    -1,
    i64::MAX,
    i64::MIN,
    (1 << 53) + 1,
    -123_456_789_012_345,
];

/// A memory operand and its bytes.
#[derive(Clone)]
enum Mem {
    F32(u32),
    F64(u64),
    I16(i16),
    I32(i32),
}

impl Mem {
    fn bytes(&self) -> Vec<u8> {
        match self {
            Mem::F32(v) => v.to_le_bytes().to_vec(),
            Mem::F64(v) => v.to_le_bytes().to_vec(),
            Mem::I16(v) => v.to_le_bytes().to_vec(),
            Mem::I32(v) => v.to_le_bytes().to_vec(),
        }
    }
    fn operand(&self) -> AsmMemoryOperand {
        match self {
            Mem::F32(_) | Mem::I32(_) => dword_ptr(ebx + M),
            Mem::F64(_) => qword_ptr(ebx + M),
            Mem::I16(_) => word_ptr(ebx + M),
        }
    }
    fn is_int(&self) -> bool {
        matches!(self, Mem::I16(_) | Mem::I32(_))
    }
}

/// The data chunk: `a` at A, `b` at B, `m` at M.
fn data(a: Ext, b: Ext, m: &[u8]) -> Vec<(u32, Vec<u8>)> {
    let mut d = vec![0u8; 48];
    d[A as usize..A as usize + 10].copy_from_slice(&a);
    d[B as usize..B as usize + 10].copy_from_slice(&b);
    d[M as usize..M as usize + m.len()].copy_from_slice(m);
    vec![(X, d)]
}

fn case(
    name: &str,
    mem: Vec<(u32, Vec<u8>)>,
    f: impl FnOnce(&mut CodeAssembler) -> Result<(), IcedError>,
) -> Case {
    let mut c = case_from_asm(name, f);
    c.mem = mem;
    c
}

/// Also compare FSW.C1.
fn with_c1(mut c: Case) -> Case {
    c.fsw_mask |= 0x0200;
    c
}

fn with_fcw(mut c: Case, fcw: u16) -> Case {
    c.init.set_fcw(fcw);
    c
}

/// Every precision (24, 53, 64 bits) × rounding mode, exceptions masked.
fn all_fcw() -> Vec<(String, u16)> {
    let mut v = Vec::new();
    for (pc, pn) in [(0u16, "pc24"), (2, "pc53"), (3, "pc64")] {
        for (rc, rn) in [(0u16, "near"), (1, "down"), (2, "up"), (3, "zero")] {
            v.push((format!("{pn}/{rn}"), 0x7F | pc << 8 | rc << 10));
        }
    }
    v
}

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

// ---- arithmetic -----------------------------------------------------------------

#[derive(Clone, Copy, Debug)]
enum Op {
    Add,
    Sub,
    Subr,
    Mul,
    Div,
    Divr,
}

const OPS: [Op; 6] = [Op::Add, Op::Sub, Op::Subr, Op::Mul, Op::Div, Op::Divr];

fn op_mem(a: &mut CodeAssembler, op: Op, m: AsmMemoryOperand) -> Result<(), IcedError> {
    match op {
        Op::Add => a.fadd(m),
        Op::Sub => a.fsub(m),
        Op::Subr => a.fsubr(m),
        Op::Mul => a.fmul(m),
        Op::Div => a.fdiv(m),
        Op::Divr => a.fdivr(m),
    }
}

fn op_int(a: &mut CodeAssembler, op: Op, m: AsmMemoryOperand) -> Result<(), IcedError> {
    match op {
        Op::Add => a.fiadd(m),
        Op::Sub => a.fisub(m),
        Op::Subr => a.fisubr(m),
        Op::Mul => a.fimul(m),
        Op::Div => a.fidiv(m),
        Op::Divr => a.fidivr(m),
    }
}

fn op_reg(
    a: &mut CodeAssembler,
    op: Op,
    d: AsmRegisterSt,
    s: AsmRegisterSt,
) -> Result<(), IcedError> {
    match op {
        Op::Add => a.fadd_2(d, s),
        Op::Sub => a.fsub_2(d, s),
        Op::Subr => a.fsubr_2(d, s),
        Op::Mul => a.fmul_2(d, s),
        Op::Div => a.fdiv_2(d, s),
        Op::Divr => a.fdivr_2(d, s),
    }
}

fn op_pop(
    a: &mut CodeAssembler,
    op: Op,
    d: AsmRegisterSt,
    s: AsmRegisterSt,
) -> Result<(), IcedError> {
    match op {
        Op::Add => a.faddp(d, s),
        Op::Sub => a.fsubp(d, s),
        Op::Subr => a.fsubrp(d, s),
        Op::Mul => a.fmulp(d, s),
        Op::Div => a.fdivp(d, s),
        Op::Divr => a.fdivrp(d, s),
    }
}

/// The memory operand sets: m32, m64, m16int, m32int.
fn mem_sets() -> Vec<(&'static str, Mem)> {
    let mut v: Vec<(&str, Mem)> = Vec::new();
    v.extend(f32_set().into_iter().map(|(n, b)| (n, Mem::F32(b))));
    v.extend(f64_set().into_iter().map(|(n, b)| (n, Mem::F64(b))));
    v.extend(I16.iter().map(|&i| ("i16", Mem::I16(i))));
    v.extend(I32.iter().map(|&i| ("i32", Mem::I32(i))));
    v
}

#[derive(Clone, Copy, Debug)]
enum RegForm {
    St0Sti,
    StiSt0,
    Pop,
}

/// `fld B; fld A` (ST0 = A, ST1 = B), then the register form.
fn reg_case(name: &str, op: Op, form: RegForm, a: Ext, b: Ext) -> Case {
    case(name, data(a, b, &[]), |c| {
        c.fld(tword_ptr(ebx + B))?;
        c.fld(tword_ptr(ebx + A))?;
        match form {
            RegForm::St0Sti => op_reg(c, op, st0, st1),
            RegForm::StiSt0 => op_reg(c, op, st1, st0),
            RegForm::Pop => op_pop(c, op, st1, st0),
        }
    })
}

fn mem_case(name: &str, op: Op, a: Ext, m: &Mem) -> Case {
    case(name, data(a, a, &m.bytes()), |c| {
        c.fld(tword_ptr(ebx + A))?;
        if m.is_int() {
            op_int(c, op, m.operand())
        } else {
            op_mem(c, op, m.operand())
        }
    })
}

#[test]
fn arithmetic_matches() {
    require_native!();
    let mut cases = Vec::new();
    for op in OPS {
        for (an, a) in f80_set() {
            for (k, (mn, m)) in mem_sets().iter().enumerate() {
                cases.push(mem_case(&format!("{op:?} {an}, mem{k} {mn}"), op, a, m));
            }
            for (bn, b) in f80_set() {
                for form in [RegForm::St0Sti, RegForm::StiSt0, RegForm::Pop] {
                    let name = format!("{op:?} {form:?} {an}, {bn}");
                    cases.push(reg_case(&name, op, form, a, b));
                }
            }
        }
    }
    check("arithmetic", &cases);
}

#[test]
fn unary_and_register_index_forms_match() {
    require_native!();
    let mut cases = Vec::new();
    for (an, a) in f80_set() {
        cases.push(with_c1(case(&format!("fchs {an}"), data(a, a, &[]), |c| {
            c.fld(tword_ptr(ebx + A))?;
            c.fchs()
        })));
        cases.push(with_c1(case(&format!("fabs {an}"), data(a, a, &[]), |c| {
            c.fld(tword_ptr(ebx + A))?;
            c.fabs()
        })));
    }
    // Deeper register indices: ST(0) = A, ST(1..7) = B, 2B, ...
    let regs = [st0, st1, st2, st3, st4, st5, st6, st7];
    for (k, &r) in regs.iter().enumerate().skip(1) {
        for op in OPS {
            let name = format!("{op:?} st0, st{k} / st{k}, st0 / p st{k}");
            cases.push(case(&name, data(pi80(), ext_f64(3.0), &[]), |c| {
                for _ in 0..7 {
                    c.fld(tword_ptr(ebx + B))?;
                    c.fadd_2(st0, st0)?;
                }
                c.fld(tword_ptr(ebx + A))?;
                op_reg(c, op, st0, r)?;
                op_reg(c, op, r, st0)?;
                op_pop(c, op, r, st0)
            }));
        }
    }
    check("unary/indices", &cases);
}

/// Instructions that leave C0, C2 and C3 alone (most, on hardware) keep them
/// when they start set.
#[test]
fn condition_codes_are_preserved() {
    require_native!();
    type Ins = fn(&mut CodeAssembler) -> Result<(), IcedError>;
    let ops: [(&str, Ins); 24] = [
        ("fadd", |c| c.fadd_2(st0, st1)),
        ("fsubp", |c| c.fsubp(st1, st0)),
        ("fmul m64", |c| c.fmul(qword_ptr(ebx + M))),
        ("fdiv m32", |c| c.fdiv(dword_ptr(ebx + M))),
        ("fidivr m16", |c| c.fidivr(word_ptr(ebx + M))),
        ("fsqrt", |c| c.fsqrt()),
        ("fchs", |c| c.fchs()),
        ("fabs", |c| c.fabs()),
        ("frndint", |c| c.frndint()),
        ("fscale", |c| c.fscale()),
        ("fxtract", |c| c.fxtract()),
        ("f2xm1", |c| c.f2xm1()),
        ("fpatan", |c| c.fpatan()),
        ("fyl2x", |c| c.fyl2x()),
        ("fyl2xp1", |c| c.fyl2xp1()),
        ("fld st1", |c| c.fld(st1)),
        ("fldpi", |c| c.fldpi()),
        ("fild m32", |c| c.fild(dword_ptr(ebx + M))),
        ("fst m64", |c| c.fst(qword_ptr(ebx + OUT))),
        ("fistp m32", |c| c.fistp(dword_ptr(ebx + OUT))),
        ("fxch", |c| c.fxch(st0, st1)),
        ("ffree st1", |c| c.ffree(st1)),
        ("fcmovb", |c| c.fcmovb(st0, st1)),
        ("fnstcw; fldcw", |c| {
            c.fnstcw(word_ptr(ebx + OUT))?;
            c.fldcw(word_ptr(ebx + OUT))
        }),
    ];
    let mut cases = Vec::new();
    for (n, op) in ops {
        for cc in [0x4500u16, 0x4700] {
            let mut c = case(
                &format!("{n} from C={cc:#06x}"),
                data(pi80(), ext_f64(3.0), &3u32.to_le_bytes()),
                |c| {
                    c.fld(tword_ptr(ebx + B))?;
                    c.fld(tword_ptr(ebx + A))?;
                    op(c)
                },
            );
            c.init.set_fsw(cc);
            cases.push(c);
        }
    }
    check("condition codes", &cases);
}

// ---- precision and rounding control -------------------------------------------

fn third80() -> Ext {
    ext(false, 0x3FFD, 0xAAAA_AAAA_AAAA_AAAB)
}

/// 1 + 2^-63 and the largest value below 2: need all 64 bits.
fn one_ulp80() -> Ext {
    ext(false, 0x3FFF, 0x8000_0000_0000_0001)
}
fn below_two80() -> Ext {
    ext(false, 0x3FFF, u64::MAX)
}

fn rounding_inputs() -> Vec<(&'static str, Ext)> {
    vec![
        ("pi", pi80()),
        ("1/3", third80()),
        ("1e300", ext_f64(1e300)),
        ("-2.5", ext_f64(-2.5)),
        ("1e-310", ext_f64(1e-310)),
        ("1+ulp", one_ulp80()),
        ("2-ulp", below_two80()),
        ("0.1", ext_f64(0.1)),
        ("-7", ext_f64(-7.0)),
    ]
}

/// Values around integer rounding boundaries and the integer ranges.
fn int_round_inputs() -> Vec<(&'static str, Ext)> {
    [
        ("2.5", 2.5),
        ("-2.5", -2.5),
        ("0.5", 0.5),
        ("-0.5", -0.5),
        ("1.5", 1.5),
        ("3.7", 3.7),
        ("-3.7", -3.7),
        ("1e10", 1e10),
        ("-1e10", -1e10),
        ("32767.5", 32767.5),
        ("-32768.5", -32768.5),
        ("-32768.4", -32768.4),
        ("2147483647.5", 2_147_483_647.5),
        ("-2147483648.5", -2_147_483_648.5),
        ("9.3e18", 9.3e18),
        ("-9.3e18", -9.3e18),
        ("inf", f64::INFINITY),
        ("1e-310", 1e-310),
        ("-0", -0.0),
    ]
    .iter()
    .map(|&(n, v)| (n, ext_f64(v)))
    .chain([
        ("qnan", ext_f64(f64::from_bits(QNAN64))),
        ("2^63-0.5", ext(false, 0x403D, u64::MAX)),
    ])
    .collect()
}

#[test]
fn precision_and_rounding_control_match() {
    require_native!();
    let mut cases = Vec::new();
    for (fname, fcw) in all_fcw() {
        for (an, a) in rounding_inputs() {
            for (bn, b) in rounding_inputs() {
                for op in [Op::Add, Op::Mul, Op::Div] {
                    let name = format!("{fname} {op:?} {an}, {bn}");
                    let c = reg_case(&name, op, RegForm::St0Sti, a, b);
                    cases.push(with_fcw(c, fcw));
                    let m = Mem::F64(ext_to_f64_bits(b));
                    let c = mem_case(&format!("{name} m64"), op, a, &m);
                    cases.push(with_fcw(c, fcw));
                }
            }
            cases.push(with_fcw(
                case(&format!("{fname} fsqrt {an}"), data(a, a, &[]), |c| {
                    c.fld(tword_ptr(ebx + A))?;
                    c.fsqrt()
                }),
                fcw,
            ));
        }
        for (an, a) in int_round_inputs() {
            for (w, mem) in [
                (16, word_ptr(ebx + OUT)),
                (32, dword_ptr(ebx + OUT)),
                (64, qword_ptr(ebx + OUT)),
            ] {
                cases.push(with_fcw(
                    case(&format!("{fname} fistp m{w} {an}"), data(a, a, &[]), |c| {
                        c.fld(tword_ptr(ebx + A))?;
                        c.fistp(mem)
                    }),
                    fcw,
                ));
            }
            cases.push(with_fcw(
                case(&format!("{fname} frndint {an}"), data(a, a, &[]), |c| {
                    c.fld(tword_ptr(ebx + A))?;
                    c.frndint()
                }),
                fcw,
            ));
        }
    }
    check("precision/rounding", &cases);
}

/// The f64 nearest an 80-bit value (round to nearest), for m64 operands.
fn ext_to_f64_bits(v: Ext) -> u64 {
    let mant = u64::from_le_bytes(v[..8].try_into().unwrap());
    let se = u16::from_le_bytes([v[8], v[9]]);
    let sign = if se & 0x8000 != 0 { -1.0 } else { 1.0 };
    let e = (se & 0x7FFF) as i32;
    if e == 0 && mant == 0 {
        return (sign * 0.0f64).to_bits();
    }
    // mant / 2^63 * 2^(e - 16383), in two steps to avoid overflow.
    let m = mant as f64 / (1u64 << 63) as f64;
    let x = m * 2f64.powi((e - 16383).clamp(-1074, 1023));
    (sign * x).to_bits()
}

// ---- loads, stores, constants --------------------------------------------------

#[test]
fn loads_stores_and_constants_match() {
    require_native!();
    let mut cases = Vec::new();
    for (n, v) in f32_set() {
        cases.push(with_c1(case(
            &format!("fld m32 {n}"),
            data(pi80(), pi80(), &v.to_le_bytes()),
            |c| c.fld(dword_ptr(ebx + M)),
        )));
    }
    for (n, v) in f64_set() {
        cases.push(with_c1(case(
            &format!("fld m64 {n}"),
            data(pi80(), pi80(), &v.to_le_bytes()),
            |c| c.fld(qword_ptr(ebx + M)),
        )));
    }
    for (n, v) in f80_set() {
        cases.push(with_c1(case(
            &format!("fld m80 {n}"),
            data(v, v, &[]),
            |c| c.fld(tword_ptr(ebx + A)),
        )));
    }
    for i in I16 {
        cases.push(with_c1(case(
            &format!("fild m16 {i}"),
            data(pi80(), pi80(), &i.to_le_bytes()),
            |c| c.fild(word_ptr(ebx + M)),
        )));
    }
    for i in I32 {
        cases.push(with_c1(case(
            &format!("fild m32 {i}"),
            data(pi80(), pi80(), &i.to_le_bytes()),
            |c| c.fild(dword_ptr(ebx + M)),
        )));
    }
    for i in I64 {
        for (fname, fcw) in [("pc24", 0x007Fu16), ("pc64", 0x037F)] {
            cases.push(with_fcw(
                with_c1(case(
                    &format!("fild m64 {i} {fname}"),
                    data(pi80(), pi80(), &i.to_le_bytes()),
                    |c| c.fild(qword_ptr(ebx + M)),
                )),
                fcw,
            ));
        }
    }
    // Stores under every rounding mode (precision control does not apply).
    let mut store_inputs = f80_set();
    store_inputs.extend(rounding_inputs());
    store_inputs.push(("1e-40", ext_f64(1e-40)));
    store_inputs.push(("1e39", ext_f64(1e39)));
    store_inputs.push(("max80", ext(false, 0x7FFE, u64::MAX)));
    for (fname, fcw) in all_fcw().into_iter().filter(|(n, _)| n.starts_with("pc64")) {
        for (n, v) in &store_inputs {
            let v = *v;
            type Store = fn(&mut CodeAssembler) -> Result<(), IcedError>;
            let stores: [(&str, Store); 7] = [
                ("fst m32", |c| c.fst(dword_ptr(ebx + OUT))),
                ("fst m64", |c| c.fst(qword_ptr(ebx + OUT))),
                ("fstp m32", |c| c.fstp(dword_ptr(ebx + OUT))),
                ("fstp m64", |c| c.fstp(qword_ptr(ebx + OUT))),
                ("fstp m80", |c| c.fstp(tword_ptr(ebx + OUT))),
                ("fist m16", |c| c.fist(word_ptr(ebx + OUT))),
                ("fist m32", |c| c.fist(dword_ptr(ebx + OUT))),
            ];
            for (sn, s) in stores {
                cases.push(with_fcw(
                    case(&format!("{fname} {sn} {n}"), data(v, v, &[]), |c| {
                        c.fld(tword_ptr(ebx + A))?;
                        s(c)
                    }),
                    fcw,
                ));
            }
        }
    }
    // Constants round per RC on real hardware (precision control does not
    // apply either: check PC 24 too).
    for (fname, fcw) in all_fcw()
        .into_iter()
        .filter(|(n, _)| !n.starts_with("pc53"))
    {
        type Konst = fn(&mut CodeAssembler) -> Result<(), IcedError>;
        let konsts: [(&str, Konst); 7] = [
            ("fld1", |c| c.fld1()),
            ("fldz", |c| c.fldz()),
            ("fldpi", |c| c.fldpi()),
            ("fldl2e", |c| c.fldl2e()),
            ("fldl2t", |c| c.fldl2t()),
            ("fldlg2", |c| c.fldlg2()),
            ("fldln2", |c| c.fldln2()),
        ];
        for (kn, k) in konsts {
            cases.push(with_fcw(
                with_c1(case(&format!("{fname} {kn}"), vec![], k)),
                fcw,
            ));
        }
    }
    check("loads/stores/constants", &cases);
}

// ---- stack manipulation ------------------------------------------------------

/// Pushes `n` distinct values: ST(k) = 3 * 2^k... (the last pushed is ST(0)).
fn push_n(c: &mut CodeAssembler, n: usize) -> Result<(), IcedError> {
    for k in 0..n {
        c.fld(tword_ptr(ebx + B))?;
        if k > 0 {
            c.fmul_2(st0, st1)?;
        }
    }
    Ok(())
}

#[test]
fn stack_manipulation_matches() {
    require_native!();
    let regs = [st0, st1, st2, st3, st4, st5, st6, st7];
    let mut cases = Vec::new();
    let d = || data(pi80(), ext_f64(-1.5), &[]);
    for (k, &r) in regs.iter().enumerate() {
        cases.push(with_c1(case(&format!("fxch st{k} (8 deep)"), d(), |c| {
            push_n(c, 8)?;
            c.fxch(st0, r)
        })));
        cases.push(with_c1(case(&format!("fld st{k} (7 deep)"), d(), |c| {
            push_n(c, 7)?;
            c.fld(r)
        })));
        cases.push(case(&format!("fst st{k} (8 deep)"), d(), |c| {
            push_n(c, 8)?;
            c.fst(r)
        }));
        cases.push(case(&format!("fstp st{k} (8 deep)"), d(), |c| {
            push_n(c, 8)?;
            c.fstp(r)
        }));
        cases.push(case(&format!("fstp st{k} (3 deep)"), d(), |c| {
            push_n(c, 3)?;
            c.fstp(r)
        }));
        cases.push(case(&format!("ffree st{k} (5 deep)"), d(), |c| {
            push_n(c, 5)?;
            c.ffree(r)
        }));
    }
    cases.push(case("fwait", d(), |c| {
        push_n(c, 2)?;
        c.wait()
    }));
    cases.push(case("fld/fstp round trip at TOP wrap", d(), |c| {
        push_n(c, 8)?;
        c.fstp(tword_ptr(ebx + OUT))?;
        c.fstp(st0)?;
        c.fld(tword_ptr(ebx + OUT))?;
        c.fxch(st0, st2)
    }));
    check("stack", &cases);
}

#[test]
fn stack_overflow_and_underflow_match() {
    require_native!();
    let d = || data(pi80(), ext_f64(-1.5), &3.0f32.to_bits().to_le_bytes());
    let mut full = case("fld1 onto a full stack (FXSAVE image)", d(), |c| c.fld1());
    full.init.set_ftw(0xFF);
    for i in 0..8 {
        full.init.set_st(i, ext_f64(i as f64 + 0.25));
    }
    full.init.set_fsw(5 << 11);
    let mut cases = vec![
        full,
        case("ninth fld m32", d(), |c| {
            push_n(c, 8)?;
            c.fld(dword_ptr(ebx + M))
        }),
        case("fld st(3) onto a full stack", d(), |c| {
            push_n(c, 8)?;
            c.fld(st3)
        }),
        case("fadd m32 on an empty stack", d(), |c| {
            c.fadd(dword_ptr(ebx + M))
        }),
        case("fadd st0, st1 with st1 empty", d(), |c| {
            c.fld1()?;
            c.fadd_2(st0, st1)
        }),
        case("faddp st1, st0 with st1 empty", d(), |c| {
            c.fld1()?;
            c.faddp(st1, st0)
        }),
        case("fst m32 on an empty stack", d(), |c| {
            c.fst(dword_ptr(ebx + OUT))
        }),
        case("fstp m80 on an empty stack", d(), |c| {
            c.fstp(tword_ptr(ebx + OUT))
        }),
        case("fistp m32 on an empty stack", d(), |c| {
            c.fistp(dword_ptr(ebx + OUT))
        }),
        case("fcomp st1 with st1 empty", d(), |c| {
            c.fld1()?;
            c.fcomp_2(st0, st1)
        }),
        case("fxch st1 with st1 empty", d(), |c| {
            c.fld1()?;
            c.fxch(st0, st1)
        }),
        case("fld st(3) with st3 empty", d(), |c| {
            c.fld1()?;
            c.fld(st3)
        }),
        case("fsqrt on an empty stack", d(), |c| c.fsqrt()),
        case("fchs on an empty stack", d(), |c| c.fchs()),
    ];
    // Two-result instructions: on underflow (ST(0) empty) and on overflow
    // (the push target non-empty) both results are the indefinite, nothing
    // is computed, and the push still happens.
    type Ins = fn(&mut CodeAssembler) -> Result<(), IcedError>;
    let two: [(&str, Ins); 3] = [
        ("fsincos", |c| c.fsincos()),
        ("fptan", |c| c.fptan()),
        ("fxtract", |c| c.fxtract()),
    ];
    for (n, op) in two {
        for cc in [0u16, 0x4700] {
            let mut e = case(&format!("{n} on an empty stack (C={cc:#x})"), d(), op);
            e.init.set_fsw(cc);
            cases.push(e);
            let mut f = case(&format!("{n} on a full stack (C={cc:#x})"), d(), |c| {
                push_n(c, 7)?;
                c.fld(tword_ptr(ebx + A))?;
                op(c)
            });
            f.init.set_fsw(cc);
            cases.push(f);
        }
        cases.push(case(&format!("{n} with 7 deep (fits)"), d(), |c| {
            push_n(c, 6)?;
            c.fld(tword_ptr(ebx + A))?;
            op(c)
        }));
    }
    // One-result host instructions on an empty stack clear C2.
    let one: [(&str, Ins); 4] = [
        ("fsin", |c| c.fsin()),
        ("fcos", |c| c.fcos()),
        ("fprem", |c| c.fprem()),
        ("fprem1", |c| c.fprem1()),
    ];
    for (n, op) in one {
        for cc in [0x0400u16, 0x4700] {
            let mut e = case(&format!("{n} on an empty stack (C={cc:#x})"), d(), op);
            e.init.set_fsw(cc);
            cases.push(e);
        }
    }
    for (n, op) in [("fprem", one[2].1), ("fprem1", one[3].1)] {
        let mut e = case(&format!("{n} with ST(1) empty (C=0x4700)"), d(), |c| {
            c.fld(tword_ptr(ebx + A))?;
            op(c)
        });
        e.init.set_fsw(0x4700);
        cases.push(e);
    }
    cases = cases.into_iter().map(with_c1).collect();
    check("stack faults", &cases);
}

// ---- compares -------------------------------------------------------------------

#[derive(Clone, Copy, Debug)]
enum Cmp {
    Fcom,
    Fcomp,
    Fucom,
    Fucomp,
    Fcompp,
    Fucompp,
    Fcomi,
    Fcomip,
    Fucomi,
    Fucomip,
}

#[test]
fn compares_match() {
    require_native!();
    let mut cases = Vec::new();
    for (an, a) in f80_set() {
        // Memory forms (fcom, fcomp, ficom, ficomp).
        for (k, (mn, m)) in mem_sets().iter().enumerate() {
            for pop in [false, true] {
                let name = format!("{} {an}, mem{k} {mn}", if pop { "pop" } else { "nopop" });
                cases.push(with_c1(case(&name, data(a, a, &m.bytes()), |c| {
                    c.fld(tword_ptr(ebx + A))?;
                    match (m.is_int(), pop) {
                        (false, false) => c.fcom(m.operand()),
                        (false, true) => c.fcomp(m.operand()),
                        (true, false) => c.ficom(m.operand()),
                        (true, true) => c.ficomp(m.operand()),
                    }
                })));
            }
        }
        // Register forms.
        for (bn, b) in f80_set() {
            for op in [
                Cmp::Fcom,
                Cmp::Fcomp,
                Cmp::Fucom,
                Cmp::Fucomp,
                Cmp::Fcompp,
                Cmp::Fucompp,
                Cmp::Fcomi,
                Cmp::Fcomip,
                Cmp::Fucomi,
                Cmp::Fucomip,
            ] {
                let name = format!("{op:?} {an}, {bn}");
                cases.push(with_c1(case(&name, data(a, b, &[]), |c| {
                    c.fld(tword_ptr(ebx + B))?;
                    c.fld(tword_ptr(ebx + A))?;
                    match op {
                        Cmp::Fcom => c.fcom_2(st0, st1),
                        Cmp::Fcomp => c.fcomp_2(st0, st1),
                        Cmp::Fucom => c.fucom(st0, st1),
                        Cmp::Fucomp => c.fucomp(st0, st1),
                        Cmp::Fcompp => c.fcompp(),
                        Cmp::Fucompp => c.fucompp(),
                        Cmp::Fcomi => c.fcomi(st0, st1),
                        Cmp::Fcomip => c.fcomip(st0, st1),
                        Cmp::Fucomi => c.fucomi(st0, st1),
                        Cmp::Fucomip => c.fucomip(st0, st1),
                    }
                })));
            }
        }
        cases.push(with_c1(case(&format!("ftst {an}"), data(a, a, &[]), |c| {
            c.fld(tword_ptr(ebx + A))?;
            c.ftst()
        })));
        cases.push(with_c1(case(&format!("fxam {an}"), data(a, a, &[]), |c| {
            c.fld(tword_ptr(ebx + A))?;
            c.fxam()
        })));
    }
    // fxam of encodings fld cannot produce, and of an empty register.
    let specials = [
        ("denormal80", ext(false, 0, 1)),
        ("-denormal80", ext(true, 0, 0x4000_0000_0000_0000)),
        ("pseudo-denormal", ext(false, 0, 1 << 63)),
        ("unnormal", ext(false, 0x3FFF, 0x4000_0000_0000_0000)),
        ("pseudo-inf", ext(true, 0x7FFF, 0)),
        ("pseudo-nan", ext(false, 0x7FFF, 0x4000_0000_0000_0001)),
        ("-qnan", ext(true, 0x7FFF, 0xC000_0000_0000_0000)),
    ];
    for (n, v) in specials {
        let mut c = with_c1(case(&format!("fxam {n} (FXSAVE image)"), vec![], |c| {
            c.fxam()
        }));
        c.init.set_fsw(2 << 11);
        c.init.set_ftw(1 << 2);
        c.init.set_st(0, v);
        cases.push(c);
    }
    for (n, v) in [("+", ext_f64(2.0)), ("-", ext_f64(-2.0))] {
        let mut c = with_c1(case(&format!("fxam empty ({n} contents)"), vec![], |c| {
            c.fxam()
        }));
        c.init.set_st(0, v);
        cases.push(c);
    }
    // fcomi/fucomip with dead flags still raise their exceptions.
    for (an, a) in [
        ("qnan", ext_f64(f64::from_bits(QNAN64))),
        ("1", ext_f64(1.0)),
    ] {
        cases.push(with_c1(case(
            &format!("fcomi {an}, snan; xor"),
            data(a, f80_set()[12].1, &[]),
            |c| {
                c.fld(tword_ptr(ebx + B))?;
                c.fld(tword_ptr(ebx + A))?;
                c.fcomi(st0, st1)?;
                c.fucomip(st0, st1)?;
                c.xor(eax, eax)
            },
        )));
    }
    check("compares", &cases);
}

/// MSVC's compare idiom: `fld; fcomp [m]; fnstsw ax; test ah, MASK; jcc`
/// sets ECX to 1 or 2 depending on the branch.
#[test]
fn msvc_compare_idiom_matches() {
    require_native!();
    let mut cases = Vec::new();
    for (an, a) in f80_set() {
        for (bn, b) in f64_set() {
            for (mask, jp) in [
                (0x41u32, false),
                (0x05, true),
                (0x44, true),
                (0x01, false),
                (0x40, false),
            ] {
                let name = format!(
                    "idiom {an} vs {bn} test ah,{mask:#x} {}",
                    if jp { "jp" } else { "jnz" }
                );
                cases.push(case(&name, data(a, a, &b.to_le_bytes()), |c| {
                    let mut taken = c.create_label();
                    let mut end = c.create_label();
                    c.fld(tword_ptr(ebx + A))?;
                    c.fcomp(qword_ptr(ebx + M))?;
                    c.fnstsw(ax)?;
                    c.test(ah, mask)?;
                    if jp {
                        c.jp(taken)?;
                    } else {
                        c.jne(taken)?;
                    }
                    c.mov(ecx, 1)?;
                    c.jmp(end)?;
                    c.set_label(&mut taken)?;
                    c.mov(ecx, 2)?;
                    c.set_label(&mut end)?;
                    c.nop()
                }));
            }
        }
    }
    check("msvc idiom", &cases);
}

#[test]
fn fcmov_matches() {
    require_native!();
    type Fcmov = fn(&mut CodeAssembler) -> Result<(), IcedError>;
    let ops: [(&str, Fcmov); 8] = [
        ("fcmovb", |c| c.fcmovb(st0, st1)),
        ("fcmove", |c| c.fcmove(st0, st1)),
        ("fcmovbe", |c| c.fcmovbe(st0, st1)),
        ("fcmovu", |c| c.fcmovu(st0, st1)),
        ("fcmovnb", |c| c.fcmovnb(st0, st1)),
        ("fcmovne", |c| c.fcmovne(st0, st1)),
        ("fcmovnbe", |c| c.fcmovnbe(st0, st1)),
        ("fcmovnu", |c| c.fcmovnu(st0, st1)),
    ];
    let mut cases = Vec::new();
    for (n, op) in ops {
        for flags in 0..8u32 {
            // CF, PF, ZF from the three bits.
            let ef = 0x2 | (flags & 1) | ((flags >> 1) & 1) << 2 | ((flags >> 2) & 1) << 6;
            let mut c = case(
                &format!("{n} cf/pf/zf={flags:03b}"),
                data(pi80(), ext_f64(-2.0), &[]),
                |c| {
                    c.fld(tword_ptr(ebx + B))?;
                    c.fld(tword_ptr(ebx + A))?;
                    op(c)
                },
            );
            c.init.eflags = ef;
            cases.push(c);
        }
    }
    check("fcmov", &cases);
}

// ---- transcendentals and other host-instruction ops ---------------------------

fn trans_inputs() -> Vec<(&'static str, Ext)> {
    [
        ("0", 0.0),
        ("-0", -0.0),
        ("0.5", 0.5),
        ("-0.5", -0.5),
        ("1", 1.0),
        ("-1", -1.0),
        ("3", 3.0),
        ("10", 10.0),
        ("100", 100.0),
        ("1e5", 1e5),
        ("1e10", 1e10),
        ("1e18", 1e18),
        ("1e19", 1e19),
        ("-1e19", -1e19),
        ("inf", f64::INFINITY),
        ("1e-310", 1e-310),
    ]
    .iter()
    .map(|&(n, v)| (n, ext_f64(v)))
    .chain([
        ("pi", pi80()),
        ("pi/2", ext(false, 0x3FFF, 0xC90F_DAA2_2168_C235)),
        ("qnan", ext_f64(f64::from_bits(QNAN64))),
        ("2^63-ulp", ext(false, 0x403D, u64::MAX)),
    ])
    .collect()
}

fn second_inputs() -> Vec<(&'static str, Ext)> {
    [
        ("1", 1.0),
        ("-1", -1.0),
        ("3", 3.0),
        ("0.5", 0.5),
        ("0", 0.0),
        ("inf", f64::INFINITY),
        ("1e10", 1e10),
        ("-2.5", -2.5),
        ("-70000", -70000.0),
    ]
    .iter()
    .map(|&(n, v)| (n, ext_f64(v)))
    .chain([("pi", pi80())])
    .collect()
}

#[test]
fn transcendentals_match() {
    require_native!();
    type Un = fn(&mut CodeAssembler) -> Result<(), IcedError>;
    // (name, op, C1 emulated)
    let unary: [(&str, Un, bool); 10] = [
        ("fsin", |c| c.fsin(), true),
        ("fcos", |c| c.fcos(), true),
        ("fsincos", |c| c.fsincos(), true),
        ("fptan", |c| c.fptan(), true),
        ("f2xm1", |c| c.f2xm1(), false),
        ("fsqrt", |c| c.fsqrt(), false),
        ("frndint", |c| c.frndint(), false),
        ("fxtract", |c| c.fxtract(), false),
        ("fabs", |c| c.fabs(), true),
        ("fchs", |c| c.fchs(), true),
    ];
    let binary: [(&str, Un, bool); 6] = [
        ("fscale", |c| c.fscale(), false),
        ("fprem", |c| c.fprem(), true),
        ("fprem1", |c| c.fprem1(), true),
        ("fpatan", |c| c.fpatan(), false),
        ("fyl2x", |c| c.fyl2x(), false),
        ("fyl2xp1", |c| c.fyl2xp1(), false),
    ];
    let mut cases = Vec::new();
    // Initial C0-C3 clear, and all set: the condition codes an instruction
    // leaves undefined must come out as on hardware (unchanged).
    for (fname, fcw, cc) in [
        ("pc53", 0x027Fu16, 0u16),
        ("pc64/up", 0x0B7F, 0),
        ("pc53 cc=1", 0x027F, 0x4700),
    ] {
        for (xn, x) in trans_inputs() {
            for (n, op, c1) in unary {
                let mut c = with_fcw(
                    case(&format!("{fname} {n} {xn}"), data(x, x, &[]), |c| {
                        c.fld(tword_ptr(ebx + A))?;
                        op(c)
                    }),
                    fcw,
                );
                if c1 {
                    c = with_c1(c);
                }
                c.init.set_fsw(cc);
                cases.push(c);
            }
            for (yn, y) in second_inputs() {
                for (n, op, c1) in binary {
                    // ST(0) = x, ST(1) = y.
                    let mut c = with_fcw(
                        case(&format!("{fname} {n} {xn}, {yn}"), data(x, y, &[]), |c| {
                            c.fld(tword_ptr(ebx + B))?;
                            c.fld(tword_ptr(ebx + A))?;
                            op(c)
                        }),
                        fcw,
                    );
                    if c1 {
                        c = with_c1(c);
                    }
                    c.init.set_fsw(cc);
                    cases.push(c);
                }
            }
        }
    }
    check("transcendentals", &cases);
}

#[test]
fn fsin_of_a_large_argument_is_incomplete() {
    require_native!();
    let x = ext_f64(1e19);
    let c = with_c1(case("fsin 1e19; fnstsw ax", data(x, x, &[]), |c| {
        c.fld(tword_ptr(ebx + A))?;
        c.fsin()?;
        c.fnstsw(ax)
    }));
    check("fsin 1e19", &[c]);
}

// ---- control, status and environment ------------------------------------------

/// Exception-raising snippets, each ending with `fld1` (C1 = 0) so a
/// following `fnstsw` is fully defined.
fn raise(c: &mut CodeAssembler, which: &str) -> Result<(), IcedError> {
    match which {
        "none" => {}
        "ZE" => {
            c.fld1()?;
            c.fldz()?;
            c.fdivp(st1, st0)?;
        }
        "IE" => {
            c.fldz()?;
            c.fldz()?;
            c.fdivp(st1, st0)?;
        }
        "DE" => {
            c.fld(qword_ptr(ebx + M))?;
        }
        "PE" => {
            c.fld1()?;
            c.fld(tword_ptr(ebx + B))?;
            c.fdivp(st1, st0)?;
        }
        "OE+PE" => {
            c.fld(tword_ptr(ebx + A))?;
            c.fstp(dword_ptr(ebx + OUT))?;
        }
        "UE+PE" => {
            c.fld(qword_ptr(ebx + M))?;
            c.fstp(dword_ptr(ebx + OUT))?;
        }
        _ => unreachable!(),
    }
    c.fld1()
}

const RAISES: [&str; 7] = ["none", "ZE", "IE", "DE", "PE", "OE+PE", "UE+PE"];

/// A = 1e300, B = 3, M = 1e-310 (f64 denormal).
fn env_data() -> Vec<(u32, Vec<u8>)> {
    data(
        ext_f64(1e300),
        ext_f64(3.0),
        &1e-310f64.to_bits().to_le_bytes(),
    )
}

/// The FIP/FCS/opcode/FDP/FDS fields of an environment at `at`: the lifter
/// stores 0, the hardware the last instruction's addresses.
fn ignore_pointers(mut c: Case, at: i32) -> Case {
    c.mem_ignore.push((X + at as u32 + 12, 16));
    c
}

#[test]
fn status_and_control_words_match() {
    require_native!();
    let mut cases = Vec::new();
    for r in RAISES {
        cases.push(with_c1(case(&format!("{r}; fnstsw ax"), env_data(), |c| {
            raise(c, r)?;
            c.fnstsw(ax)
        })));
        cases.push(with_c1(case(
            &format!("{r}; fnstsw m16"),
            env_data(),
            |c| {
                raise(c, r)?;
                c.fnstsw(word_ptr(ebx + OUT))
            },
        )));
        cases.push(with_c1(case(
            &format!("{r}; fnclex; fnstsw ax"),
            env_data(),
            |c| {
                raise(c, r)?;
                c.fnclex()?;
                c.fnstsw(ax)
            },
        )));
        cases.push(with_c1(case(
            &format!("{r}; fninit; fnstsw ax"),
            env_data(),
            |c| {
                raise(c, r)?;
                c.fninit()?;
                c.fnstsw(ax)?;
                c.fnstcw(word_ptr(ebx + OUT))
            },
        )));
    }
    // Sticky flags already set in the initial FSW: kept, and cleared by
    // fnclex / fninit.
    for (n, tail) in [("keep", 0), ("fnclex", 1), ("fninit", 2)] {
        let mut c = with_c1(case(&format!("initial flags; {n}"), env_data(), |c| {
            c.fld1()?;
            match tail {
                1 => c.fnclex()?,
                2 => c.fninit()?,
                _ => {}
            }
            c.fnstsw(ax)
        }));
        c.init.set_fsw(0x0035);
        cases.push(c);
    }
    for (fname, fcw) in all_fcw() {
        cases.push(with_fcw(
            case(&format!("fnstcw {fname}"), env_data(), |c| {
                c.fnstcw(word_ptr(ebx + OUT))
            }),
            fcw,
        ));
    }
    // fldcw then arithmetic: the new rounding/precision applies at once.
    for v in [
        0x037Fu16, 0x007F, 0x0C7F, 0x1F7F, 0xF27F, 0x0A7F, 0x047F, 0x027F,
    ] {
        let mut d = env_data();
        d.push((X + OUT as u32 + 8, v.to_le_bytes().to_vec()));
        cases.push(case(&format!("fldcw {v:#06x}"), d, |c| {
            c.fld1()?;
            c.fld(tword_ptr(ebx + B))?;
            c.fdivp(st1, st0)?;
            c.fldcw(word_ptr(ebx + OUT + 8))?;
            c.fld1()?;
            c.fld(tword_ptr(ebx + B))?;
            c.fdivp(st1, st0)?;
            c.fnstcw(word_ptr(ebx + OUT))
        }));
    }
    check("status/control", &cases);
}

#[test]
fn environment_round_trips_match() {
    require_native!();
    let mut cases = Vec::new();
    for r in RAISES {
        cases.push(ignore_pointers(
            with_c1(case(&format!("{r}; fnstenv"), env_data(), |c| {
                raise(c, r)?;
                c.fld(tword_ptr(ebx + A))?;
                c.fldz()?;
                c.fstp(st3)?;
                c.fnstenv(ptr(ebx + OUT))?;
                // fnstenv masks all exceptions: visible through fnstcw.
                c.fnstcw(word_ptr(ebx + OUT + 40))
            })),
            OUT,
        ));
        cases.push(ignore_pointers(
            with_c1(case(
                &format!("{r}; fnstenv; fld1; fldenv"),
                env_data(),
                |c| {
                    raise(c, r)?;
                    c.fnstenv(ptr(ebx + OUT))?;
                    c.fld1()?;
                    c.fld1()?;
                    c.fldenv(ptr(ebx + OUT))
                },
            )),
            OUT,
        ));
        cases.push(ignore_pointers(
            with_c1(case(&format!("{r}; fnsave"), env_data(), |c| {
                raise(c, r)?;
                c.fld(tword_ptr(ebx + A))?;
                c.fnsave(ptr(ebx + OUT))?;
                c.fnstcw(word_ptr(ebx + OUT + 120))?;
                c.fnstsw(word_ptr(ebx + OUT + 122))
            })),
            OUT,
        ));
        cases.push(ignore_pointers(
            with_c1(case(
                &format!("{r}; fnsave; fld1; frstor"),
                env_data(),
                |c| {
                    raise(c, r)?;
                    c.fld(tword_ptr(ebx + A))?;
                    c.fnsave(ptr(ebx + OUT))?;
                    c.fld1()?;
                    c.fldpi()?;
                    c.frstor(ptr(ebx + OUT))
                },
            )),
            OUT,
        ));
    }
    // Crafted images: TOP 5, C0/C2/C3, flags, FCW round-up/pc64, tags
    // 00/01/10/11 in various physical registers.
    let mut env = vec![0u8; 108];
    env[0..2].copy_from_slice(&0x0B7Fu16.to_le_bytes());
    env[4..6].copy_from_slice(&((5u16 << 11) | 0x4500 | 0x0021).to_le_bytes());
    // physical 0: valid, 1: empty, 2: zero, 3: special, 4: empty, 5: valid,
    // 6: valid, 7: empty.
    let tag: u16 = 0b11_00_00_11_10_01_11_00;
    env[8..10].copy_from_slice(&tag.to_le_bytes());
    for i in 0..8 {
        let v = ext_f64(i as f64 * 1.25 - 2.0);
        env[28 + 10 * i..38 + 10 * i].copy_from_slice(&v);
    }
    let mut d = env_data();
    d.push((X + 0x100, env));
    cases.push(with_c1(case("fldenv crafted", d.clone(), |c| {
        c.fldenv(ptr(ebx + 0x100))?;
        c.fnstsw(ax)
    })));
    cases.push(with_c1(case("frstor crafted", d.clone(), |c| {
        c.frstor(ptr(ebx + 0x100))?;
        c.fnstsw(ax)?;
        c.fnstcw(word_ptr(ebx + OUT))
    })));
    cases.push(ignore_pointers(
        with_c1(case("frstor crafted; fnsave", d.clone(), |c| {
            c.frstor(ptr(ebx + 0x100))?;
            c.fnsave(ptr(ebx + OUT))
        })),
        OUT,
    ));
    cases.push(ignore_pointers(
        with_c1(case("frstor crafted; fnstenv", d, |c| {
            c.frstor(ptr(ebx + 0x100))?;
            c.fnstenv(ptr(ebx + OUT))
        })),
        OUT,
    ));
    // Tag word classes from fnstenv: zero, denormal, unnormal, NaN, inf.
    let mut c = ignore_pointers(
        case("fnstenv tag classes (FXSAVE image)", vec![], |c| {
            c.fnstenv(ptr(ebx + OUT))
        }),
        OUT,
    );
    c.init.set_fsw(1 << 11);
    c.init.set_ftw(0b1111_1110);
    let regs = [
        ext_f64(0.0),
        ext(false, 0, 1),
        ext(false, 0x3FFF, 0x4000_0000_0000_0000),
        ext_f64(f64::INFINITY),
        ext_f64(f64::NAN),
        ext_f64(-3.5),
        ext(true, 0, 1 << 63),
        ext(false, 0x7FFF, 0),
    ];
    for (i, v) in regs.iter().enumerate() {
        c.init.set_st(i, *v);
    }
    cases.push(c);
    check("environment", &cases);
}
