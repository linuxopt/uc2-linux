//! Differential tests of the integer instruction lifting (Task 10).
//!
//! Each family is one table of instruction forms; every form runs over the
//! cross product of its operand slots' input vectors (by default the 16
//! fixed vectors [`V`]) with CF = 0 and 1, in one `run_cases` call.

use difftest::{Case, DATA, STACK, case_from_asm, case_from_bytes, native_available, run_cases};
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

/// The 16 fixed input vectors per operand slot.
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
const EBX: usize = 3;
const EBP: usize = 5;

/// EBX in every case: memory operands are `[ebx+8]`.
const EBX_BASE: u32 = DATA + 0x8000;
const MEM: u32 = EBX_BASE + 8;
const ESP_BASE: u32 = STACK + 0xF000;

#[derive(Clone, Copy, Debug)]
enum Slot {
    /// GPR `.0` (EAX = 0 … EDI = 7) at width `.1` (8 = low byte).
    Reg(usize, u32),
    /// The high byte (AH, CH, DH, BH) of GPR `.0`.
    Hi(usize),
    /// `bits` of memory at an address.
    At(u32, u32),
    /// The value passed to the form's emitter (an immediate).
    Imm,
    /// The whole initial EFLAGS (overrides the CF loop).
    Eflags,
}

type Emit = fn(&mut CodeAssembler, u32) -> Result<(), IcedError>;

struct Form {
    name: String,
    slots: Vec<(Slot, Vec<u32>)>,
    emit: Emit,
    /// Input combinations to run (others would fault).
    ok: fn(&[u32]) -> bool,
}

impl Form {
    fn only(mut self, ok: fn(&[u32]) -> bool) -> Form {
        self.ok = ok;
        self
    }
}

fn r(reg: usize, bits: u32) -> (Slot, Vec<u32>) {
    (Slot::Reg(reg, bits), V.to_vec())
}
fn hi(reg: usize) -> (Slot, Vec<u32>) {
    (Slot::Hi(reg), V.to_vec())
}
/// `[ebx+8]` at `bits`.
fn m(bits: u32) -> (Slot, Vec<u32>) {
    (Slot::At(MEM, bits), V.to_vec())
}
fn imm() -> (Slot, Vec<u32>) {
    (Slot::Imm, V.to_vec())
}
fn with(s: (Slot, Vec<u32>), vals: &[u32]) -> (Slot, Vec<u32>) {
    (s.0, vals.to_vec())
}

macro_rules! form {
    ($name:expr, [$($slot:expr),* $(,)?], |$a:ident, $v:pat_param| $body:expr) => {
        Form {
            name: $name.to_string(),
            slots: vec![$($slot),*],
            emit: |$a: &mut CodeAssembler, $v: u32| $body,
            ok: |_| true,
        }
    };
}

fn make(f: &Form, vals: &[u32], cf: u32) -> Case {
    let imm = f
        .slots
        .iter()
        .zip(vals)
        .find(|((s, _), _)| matches!(s, Slot::Imm))
        .map_or(0, |(_, &v)| v);
    let shown: Vec<String> = vals.iter().map(|v| format!("{v:#x}")).collect();
    let name = format!("{} [{}] cf={cf}", f.name, shown.join(","));
    let mut c = case_from_asm(&name, |a| (f.emit)(a, imm));
    for ((slot, _), &v) in f.slots.iter().zip(vals) {
        let g = &mut c.init.regs;
        match *slot {
            Slot::Reg(k, 32) => g[k] = v,
            Slot::Reg(k, 16) => g[k] = (g[k] & !0xFFFF) | (v & 0xFFFF),
            Slot::Reg(k, _) => g[k] = (g[k] & !0xFF) | (v & 0xFF),
            Slot::Hi(k) => g[k] = (g[k] & !0xFF00) | ((v & 0xFF) << 8),
            Slot::At(addr, bits) => {
                let bytes = (v as u64).to_le_bytes()[..bits as usize / 8].to_vec();
                c.mem.push((addr, bytes));
            }
            Slot::Imm => {}
            Slot::Eflags => c.init.eflags = v,
        }
    }
    if !f.slots.iter().any(|(s, _)| matches!(s, Slot::Eflags)) {
        c.init.eflags = (c.init.eflags & !1) | cf;
    }
    c
}

/// Every form × the cross product of its slots' vectors × CF ∈ {0, 1}.
fn expand(forms: &[Form]) -> Vec<Case> {
    let mut out = Vec::new();
    for f in forms {
        let mut idx = vec![0usize; f.slots.len()];
        'combos: loop {
            let vals: Vec<u32> = f
                .slots
                .iter()
                .zip(&idx)
                .map(|((_, vs), &k)| vs[k])
                .collect();
            if (f.ok)(&vals) {
                for cf in 0..2 {
                    out.push(make(f, &vals, cf));
                }
            }
            let mut p = 0;
            loop {
                if p == idx.len() {
                    break 'combos;
                }
                idx[p] += 1;
                if idx[p] < f.slots[p].1.len() {
                    break;
                }
                idx[p] = 0;
                p += 1;
            }
        }
    }
    out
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

// ---- add adc sub sbb cmp and or xor test -----------------------------------

macro_rules! alu_forms {
    ($m:ident) => {{
        let n = stringify!($m);
        vec![
            form!(format!("{n} eax,ecx"), [r(EAX, 32), r(ECX, 32)], |a, _| a
                .$m(eax, ecx)),
            form!(format!("{n} ax,cx"), [r(EAX, 16), r(ECX, 16)], |a, _| a
                .$m(ax, cx)),
            form!(format!("{n} al,cl"), [r(EAX, 8), r(ECX, 8)], |a, _| a
                .$m(al, cl)),
            form!(format!("{n} ah,ch"), [hi(EAX), hi(ECX)], |a, _| a
                .$m(ah, ch)),
            form!(format!("{n} bh,dl"), [hi(EBX), r(EDX, 8)], |a, _| a
                .$m(bh, dl)),
            form!(format!("{n} dl,bh"), [r(EDX, 8), hi(EBX)], |a, _| a
                .$m(dl, bh)),
            form!(format!("{n} [ebx+8],ecx"), [m(32), r(ECX, 32)], |a, _| a
                .$m(dword_ptr(ebx + 8), ecx)),
            form!(format!("{n} ecx,[ebx+8]"), [r(ECX, 32), m(32)], |a, _| a
                .$m(ecx, dword_ptr(ebx + 8))),
            form!(format!("{n} [ebx+8],cx"), [m(16), r(ECX, 16)], |a, _| a
                .$m(word_ptr(ebx + 8), cx)),
            form!(format!("{n} cx,[ebx+8]"), [r(ECX, 16), m(16)], |a, _| a
                .$m(cx, word_ptr(ebx + 8))),
            form!(format!("{n} [ebx+8],dh"), [m(8), hi(EDX)], |a, _| a
                .$m(byte_ptr(ebx + 8), dh)),
            form!(format!("{n} ch,[ebx+8]"), [hi(ECX), m(8)], |a, _| a
                .$m(ch, byte_ptr(ebx + 8))),
            form!(format!("{n} eax,imm"), [r(EAX, 32), imm()], |a, v| a
                .$m(eax, v as i32)),
            form!(format!("{n} edx,imm"), [r(EDX, 32), imm()], |a, v| a
                .$m(edx, v as i32)),
            form!(format!("{n} ax,imm"), [r(EAX, 16), imm()], |a, v| a
                .$m(ax, (v & 0xFFFF) as i32)),
            form!(format!("{n} cl,imm"), [r(ECX, 8), imm()], |a, v| a
                .$m(cl, (v & 0xFF) as i32)),
            form!(format!("{n} dword [ebx+8],imm"), [m(32), imm()], |a, v| a
                .$m(dword_ptr(ebx + 8), v as i32)),
            form!(format!("{n} word [ebx+8],imm"), [m(16), imm()], |a, v| a
                .$m(word_ptr(ebx + 8), (v & 0xFFFF) as i32)),
            form!(format!("{n} byte [ebx+8],imm"), [m(8), imm()], |a, v| a
                .$m(byte_ptr(ebx + 8), (v & 0xFF) as i32)),
        ]
    }};
}

#[test]
fn arith() {
    require_native!();
    let mut forms = alu_forms!(add);
    forms.extend(alu_forms!(adc));
    forms.extend(alu_forms!(sub));
    forms.extend(alu_forms!(sbb));
    forms.extend(alu_forms!(cmp));
    check("arith", &expand(&forms));
}

#[test]
fn logic() {
    require_native!();
    let mut forms = alu_forms!(and);
    forms.extend(alu_forms!(or));
    forms.extend(alu_forms!(xor));
    forms.extend([
        form!("test eax,ecx", [r(EAX, 32), r(ECX, 32)], |a, _| a
            .test(eax, ecx)),
        form!("test ax,cx", [r(EAX, 16), r(ECX, 16)], |a, _| a
            .test(ax, cx)),
        form!("test al,cl", [r(EAX, 8), r(ECX, 8)], |a, _| a.test(al, cl)),
        form!("test ah,bh", [hi(EAX), hi(EBX)], |a, _| a.test(ah, bh)),
        form!("test [ebx+8],ecx", [m(32), r(ECX, 32)], |a, _| a
            .test(dword_ptr(ebx + 8), ecx)),
        form!("test [ebx+8],cx", [m(16), r(ECX, 16)], |a, _| a
            .test(word_ptr(ebx + 8), cx)),
        form!("test [ebx+8],ch", [m(8), hi(ECX)], |a, _| a
            .test(byte_ptr(ebx + 8), ch)),
        form!("test eax,imm", [r(EAX, 32), imm()], |a, v| a
            .test(eax, v as i32)),
        form!("test edx,imm", [r(EDX, 32), imm()], |a, v| a
            .test(edx, v as i32)),
        form!("test ax,imm", [r(EAX, 16), imm()], |a, v| a
            .test(ax, (v & 0xFFFF) as i32)),
        form!("test dh,imm", [hi(EDX), imm()], |a, v| a
            .test(dh, (v & 0xFF) as i32)),
        form!("test dword [ebx+8],imm", [m(32), imm()], |a, v| a
            .test(dword_ptr(ebx + 8), v as i32)),
        form!("test word [ebx+8],imm", [m(16), imm()], |a, v| a
            .test(word_ptr(ebx + 8), (v & 0xFFFF) as i32)),
        form!("test byte [ebx+8],imm", [m(8), imm()], |a, v| a
            .test(byte_ptr(ebx + 8), (v & 0xFF) as i32)),
    ]);
    check("logic", &expand(&forms));
}

// ---- inc dec neg not ---------------------------------------------------------

macro_rules! unary_forms {
    ($m:ident) => {{
        let n = stringify!($m);
        vec![
            form!(format!("{n} eax"), [r(EAX, 32)], |a, _| a.$m(eax)),
            form!(format!("{n} esi"), [r(6, 32)], |a, _| a.$m(esi)),
            form!(format!("{n} cx"), [r(ECX, 16)], |a, _| a.$m(cx)),
            form!(format!("{n} dl"), [r(EDX, 8)], |a, _| a.$m(dl)),
            form!(format!("{n} ah"), [hi(EAX)], |a, _| a.$m(ah)),
            form!(format!("{n} bh"), [hi(EBX)], |a, _| a.$m(bh)),
            form!(format!("{n} dword [ebx+8]"), [m(32)], |a, _| a
                .$m(dword_ptr(ebx + 8))),
            form!(format!("{n} word [ebx+8]"), [m(16)], |a, _| a
                .$m(word_ptr(ebx + 8))),
            form!(format!("{n} byte [ebx+8]"), [m(8)], |a, _| a
                .$m(byte_ptr(ebx + 8))),
        ]
    }};
}

#[test]
fn unary() {
    require_native!();
    let mut forms = unary_forms!(inc);
    forms.extend(unary_forms!(dec));
    forms.extend(unary_forms!(neg));
    forms.extend(unary_forms!(not));
    check("unary", &expand(&forms));
}

// ---- shl sal shr sar rol ror rcl rcr -------------------------------------------

const CL_COUNTS: [u32; 15] = [
    0, 1, 7, 8, 9, 15, 16, 17, 31, 32, 33, 0x40, 0x7F, 0x80, 0xFF,
];
/// Includes counts that are 0 and 1 modulo 9 and 17 (8/16-bit rcl/rcr).
const IMM_COUNTS: [u32; 16] = [0, 1, 2, 7, 8, 9, 10, 15, 16, 17, 18, 19, 27, 28, 31, 32];

macro_rules! shift_forms {
    ($m:ident) => {{
        let n = stringify!($m);
        let cl_ = || with((Slot::Reg(ECX, 8), vec![]), &CL_COUNTS);
        let im = || with(imm(), &IMM_COUNTS);
        vec![
            form!(format!("{n} eax,cl"), [r(EAX, 32), cl_()], |a, _| a
                .$m(eax, cl)),
            form!(format!("{n} ax,cl"), [r(EAX, 16), cl_()], |a, _| a
                .$m(ax, cl)),
            form!(format!("{n} dl,cl"), [r(EDX, 8), cl_()], |a, _| a
                .$m(dl, cl)),
            form!(format!("{n} ah,cl"), [hi(EAX), cl_()], |a, _| a.$m(ah, cl)),
            form!(format!("{n} dword [ebx+8],cl"), [m(32), cl_()], |a, _| a
                .$m(dword_ptr(ebx + 8), cl)),
            form!(format!("{n} word [ebx+8],cl"), [m(16), cl_()], |a, _| a
                .$m(word_ptr(ebx + 8), cl)),
            form!(format!("{n} byte [ebx+8],cl"), [m(8), cl_()], |a, _| a
                .$m(byte_ptr(ebx + 8), cl)),
            form!(format!("{n} eax,imm"), [r(EAX, 32), im()], |a, v| a
                .$m(eax, v)),
            form!(format!("{n} ax,imm"), [r(EAX, 16), im()], |a, v| a
                .$m(ax, v)),
            form!(format!("{n} dl,imm"), [r(EDX, 8), im()], |a, v| a.$m(dl, v)),
            form!(format!("{n} dword [ebx+8],imm"), [m(32), im()], |a, v| a
                .$m(dword_ptr(ebx + 8), v)),
            form!(format!("{n} word [ebx+8],imm"), [m(16), im()], |a, v| a
                .$m(word_ptr(ebx + 8), v)),
            form!(format!("{n} byte [ebx+8],imm"), [m(8), im()], |a, v| a
                .$m(byte_ptr(ebx + 8), v)),
        ]
    }};
}

#[test]
fn shifts() {
    require_native!();
    let mut forms = shift_forms!(shl);
    forms.extend(shift_forms!(sal));
    forms.extend(shift_forms!(shr));
    forms.extend(shift_forms!(sar));
    let mut cases = expand(&forms);
    // `C1 /n 01`: count 1 as an imm8 (the assembler picks `D1` for 1).
    for (name, modrm) in [
        ("shl", 0xE0),
        ("shr", 0xE8),
        ("sar", 0xF8),
        ("rol", 0xC0),
        ("ror", 0xC8),
        ("rcl", 0xD0),
        ("rcr", 0xD8),
    ] {
        for v in V {
            for cf in 0..2 {
                let mut c = case_from_bytes(
                    &format!("{name} eax,imm8 1 (C1) [{v:#x}] cf={cf}"),
                    vec![0xC1, modrm, 0x01],
                );
                c.init.regs[EAX] = v;
                c.init.eflags = (c.init.eflags & !1) | cf;
                cases.push(c);
            }
        }
    }
    check("shifts", &cases);
}

/// `rcl dl, 9` rotates by 0 but sets OF from the incoming CF, so the CF
/// from `add` must stay live across it (R26).
#[test]
fn rcl_by_width_plus_one_reads_cf() {
    require_native!();
    let forms = vec![form!(
        "add al,bh; rcl dl,9; seto cl; clc",
        [r(EAX, 8), with(hi(EBX), &[0, 0x80, 0xFF]), r(EDX, 8)],
        |a, _| {
            a.add(al, bh)?;
            a.rcl(dl, 9)?;
            a.seto(cl)?;
            a.clc()
        }
    )];
    check("rcl_by_width_plus_one_reads_cf", &expand(&forms));
}

#[test]
fn rotates() {
    require_native!();
    let mut forms = shift_forms!(rol);
    forms.extend(shift_forms!(ror));
    forms.extend(shift_forms!(rcl));
    forms.extend(shift_forms!(rcr));
    check("rotates", &expand(&forms));
}

// ---- shld shrd ------------------------------------------------------------------

const DBL_COUNTS: [u32; 10] = [0, 1, 15, 16, 17, 18, 24, 30, 31, 32];

macro_rules! double_forms {
    ($m:ident) => {{
        let n = stringify!($m);
        let cl_ = || with((Slot::Reg(ECX, 8), vec![]), &DBL_COUNTS);
        let im = || with(imm(), &DBL_COUNTS);
        vec![
            form!(
                format!("{n} eax,edx,cl"),
                [r(EAX, 32), r(EDX, 32), cl_()],
                |a, _| a.$m(eax, edx, cl)
            ),
            form!(
                format!("{n} eax,edx,imm"),
                [r(EAX, 32), r(EDX, 32), im()],
                |a, v| a.$m(eax, edx, v)
            ),
            form!(
                format!("{n} ax,dx,cl"),
                [r(EAX, 16), r(EDX, 16), cl_()],
                |a, _| a.$m(ax, dx, cl)
            ),
            form!(
                format!("{n} ax,dx,imm"),
                [r(EAX, 16), r(EDX, 16), im()],
                |a, v| a.$m(ax, dx, v)
            ),
            form!(
                format!("{n} [ebx+8],edx,cl"),
                [m(32), r(EDX, 32), cl_()],
                |a, _| a.$m(dword_ptr(ebx + 8), edx, cl)
            ),
            form!(
                format!("{n} [ebx+8],dx,imm"),
                [m(16), r(EDX, 16), im()],
                |a, v| a.$m(word_ptr(ebx + 8), dx, v)
            ),
        ]
    }};
}

#[test]
fn double_shifts() {
    require_native!();
    let mut forms = double_forms!(shld);
    forms.extend(double_forms!(shrd));
    check("double_shifts", &expand(&forms));
}

// ---- mul imul div idiv cbw cwde cwd cdq -------------------------------------------

macro_rules! mul1_forms {
    ($m:ident) => {{
        let n = stringify!($m);
        vec![
            form!(format!("{n} ecx"), [r(EAX, 32), r(ECX, 32)], |a, _| a
                .$m(ecx)),
            form!(format!("{n} cx"), [r(EAX, 16), r(ECX, 16)], |a, _| a.$m(cx)),
            form!(format!("{n} cl"), [r(EAX, 8), r(ECX, 8)], |a, _| a.$m(cl)),
            form!(format!("{n} bh"), [r(EAX, 8), hi(EBX)], |a, _| a.$m(bh)),
            form!(format!("{n} ah"), [r(EAX, 16)], |a, _| a.$m(ah)),
            form!(format!("{n} dword [ebx+8]"), [r(EAX, 32), m(32)], |a, _| a
                .$m(dword_ptr(ebx + 8))),
            form!(format!("{n} word [ebx+8]"), [r(EAX, 16), m(16)], |a, _| a
                .$m(word_ptr(ebx + 8))),
            form!(format!("{n} byte [ebx+8]"), [r(EAX, 8), m(8)], |a, _| a
                .$m(byte_ptr(ebx + 8))),
        ]
    }};
}

/// Values for the dividend's high half.
const HI: [u32; 8] = [
    0,
    1,
    0x7F,
    0x80,
    0xFFFF,
    0x7FFF_FFFF,
    0xFFFF_FFFF,
    0x1234_5678,
];

fn mask(bits: u32) -> u64 {
    (1u64 << bits) - 1
}

fn sext(v: u64, bits: u32) -> i128 {
    ((v << (64 - bits)) as i64 >> (64 - bits)) as i128
}

/// (dividend, divisor) of a div/idiv form's slot values: 8-bit forms are
/// [AX, src], wider ones [lo, hi, src].
fn dividend<const W: u32>(v: &[u32]) -> (u64, u64) {
    if W == 8 {
        (v[0] as u64 & 0xFFFF, v[1] as u64 & 0xFF)
    } else {
        let (lo, hi) = (v[0] as u64 & mask(W), v[1] as u64 & mask(W));
        ((hi << W) | lo, v[2] as u64 & mask(W))
    }
}

fn div_ok<const W: u32>(v: &[u32]) -> bool {
    let (n, d) = dividend::<W>(v);
    d != 0 && n / d <= mask(W)
}

fn idiv_ok<const W: u32>(v: &[u32]) -> bool {
    let (n, d) = dividend::<W>(v);
    let (n, d) = (sext(n, 2 * W), sext(d, W));
    if d == 0 {
        return false;
    }
    let q = n / d;
    q >= -(1i128 << (W - 1)) && q < (1i128 << (W - 1))
}

macro_rules! div_forms {
    ($m:ident, $ok:ident) => {{
        let n = stringify!($m);
        let hi16 = || with(r(EDX, 16), &HI);
        let hi32 = || with(r(EDX, 32), &HI);
        vec![
            form!(
                format!("{n} ecx"),
                [r(EAX, 32), hi32(), r(ECX, 32)],
                |a, _| a.$m(ecx)
            )
            .only($ok::<32>),
            form!(
                format!("{n} cx"),
                [r(EAX, 16), hi16(), r(ECX, 16)],
                |a, _| a.$m(cx)
            )
            .only($ok::<16>),
            form!(format!("{n} cl"), [r(EAX, 16), r(ECX, 8)], |a, _| a.$m(cl)).only($ok::<8>),
            form!(format!("{n} bh"), [r(EAX, 16), hi(EBX)], |a, _| a.$m(bh)).only($ok::<8>),
            form!(
                format!("{n} dword [ebx+8]"),
                [r(EAX, 32), hi32(), m(32)],
                |a, _| a.$m(dword_ptr(ebx + 8))
            )
            .only($ok::<32>),
            form!(
                format!("{n} word [ebx+8]"),
                [r(EAX, 16), hi16(), m(16)],
                |a, _| a.$m(word_ptr(ebx + 8))
            )
            .only($ok::<16>),
            form!(format!("{n} byte [ebx+8]"), [r(EAX, 16), m(8)], |a, _| a
                .$m(byte_ptr(ebx + 8)))
            .only($ok::<8>),
        ]
    }};
}

#[test]
fn muldiv() {
    require_native!();
    let mut forms = mul1_forms!(mul);
    forms.extend(mul1_forms!(imul));
    forms.extend([
        form!("imul eax,ecx", [r(EAX, 32), r(ECX, 32)], |a, _| a
            .imul_2(eax, ecx)),
        form!("imul ax,cx", [r(EAX, 16), r(ECX, 16)], |a, _| a
            .imul_2(ax, cx)),
        form!("imul ecx,[ebx+8]", [r(ECX, 32), m(32)], |a, _| a
            .imul_2(ecx, dword_ptr(ebx + 8))),
        form!("imul cx,[ebx+8]", [r(ECX, 16), m(16)], |a, _| a
            .imul_2(cx, word_ptr(ebx + 8))),
        form!("imul eax,ecx,imm", [r(ECX, 32), imm()], |a, v| a
            .imul_3(eax, ecx, v as i32)),
        form!("imul ax,cx,imm", [r(ECX, 16), imm()], |a, v| a.imul_3(
            ax,
            cx,
            (v & 0xFFFF) as i32
        )),
        form!("imul ecx,[ebx+8],imm", [m(32), imm()], |a, v| a.imul_3(
            ecx,
            dword_ptr(ebx + 8),
            v as i32
        )),
        form!("imul cx,[ebx+8],imm", [m(16), imm()], |a, v| a.imul_3(
            cx,
            word_ptr(ebx + 8),
            (v & 0xFFFF) as i32
        )),
    ]);
    forms.extend(div_forms!(div, div_ok));
    forms.extend(div_forms!(idiv, idiv_ok));
    forms.extend([
        form!("cbw", [r(EAX, 32)], |a, _| a.cbw()),
        form!("cwde", [r(EAX, 32)], |a, _| a.cwde()),
        form!("cwd", [r(EAX, 32)], |a, _| a.cwd()),
        form!("cdq", [r(EAX, 32)], |a, _| a.cdq()),
    ]);
    check("muldiv", &expand(&forms));
}

#[test]
fn div_by_zero_faults_on_both_sides() {
    require_native!();
    // Both sides stop: natively with SIGFPE, lifted in uc2_unimpl (abort).
    let cases: Vec<Case> = [
        case_from_asm("div ecx (0)", |a| {
            a.xor(ecx, ecx)?;
            a.div(ecx)
        }),
        case_from_asm("idiv ecx (INT_MIN/-1)", |a| {
            a.mov(eax, 0)?;
            a.mov(edx, 0x8000_0000u32)?;
            a.mov(ecx, -1)?;
            a.idiv(ecx)
        }),
        case_from_asm("div cl (overflow)", |a| {
            a.mov(eax, 0x1000)?;
            a.mov(ecx, 2)?;
            a.div(cl)
        }),
    ]
    .into_iter()
    .map(|c| Case {
        expect_fault: true,
        ..c
    })
    .collect();
    let m = run_cases(&cases);
    // The lifted side aborts (SIGABRT), the native one gets SIGFPE: both
    // are faults, so the only mismatches are the differing signals.
    assert_eq!(m.len(), 3, "{m:#?}");
    for x in &m {
        assert_eq!(x.field, "status", "{x:#?}");
        assert!(x.native.contains("SIGFPE"), "{x:#?}");
        assert!(x.lifted.contains("SIGABRT"), "{x:#?}");
    }
}

// ---- bt bts btr btc bsf bsr bswap ----------------------------------------------------

/// `bt [ebx+8], r32` addresses `ebx + 8 + (off >> 3)`: stay in the data page.
fn bt_mem_ok(v: &[u32]) -> bool {
    ((v[1] as i32) >> 3).unsigned_abs() < 0x7000
}

macro_rules! bt_forms {
    ($m:ident) => {{
        let n = stringify!($m);
        vec![
            form!(format!("{n} eax,ecx"), [r(EAX, 32), r(ECX, 32)], |a, _| a
                .$m(eax, ecx)),
            form!(format!("{n} ax,cx"), [r(EAX, 16), r(ECX, 16)], |a, _| a
                .$m(ax, cx)),
            form!(format!("{n} eax,imm"), [r(EAX, 32), imm()], |a, v| a
                .$m(eax, (v & 0xFF) as i32)),
            form!(format!("{n} ax,imm"), [r(EAX, 16), imm()], |a, v| a
                .$m(ax, (v & 0xFF) as i32)),
            form!(format!("{n} [ebx+8],ecx"), [m(32), r(ECX, 32)], |a, _| a
                .$m(dword_ptr(ebx + 8), ecx))
            .only(bt_mem_ok),
            form!(format!("{n} [ebx+8],cx"), [m(16), r(ECX, 16)], |a, _| a
                .$m(word_ptr(ebx + 8), cx)),
            form!(format!("{n} dword [ebx+8],imm"), [m(32), imm()], |a, v| a
                .$m(dword_ptr(ebx + 8), (v & 0xFF) as i32)),
            form!(format!("{n} word [ebx+8],imm"), [m(16), imm()], |a, v| a
                .$m(word_ptr(ebx + 8), (v & 0xFF) as i32)),
        ]
    }};
}

macro_rules! bs_forms {
    ($m:ident) => {{
        let n = stringify!($m);
        vec![
            form!(format!("{n} eax,ecx"), [r(EAX, 32), r(ECX, 32)], |a, _| a
                .$m(eax, ecx)),
            form!(format!("{n} ax,cx"), [r(EAX, 16), r(ECX, 16)], |a, _| a
                .$m(ax, cx)),
            form!(format!("{n} eax,[ebx+8]"), [r(EAX, 32), m(32)], |a, _| a
                .$m(eax, dword_ptr(ebx + 8))),
            form!(format!("{n} ax,[ebx+8]"), [r(EAX, 16), m(16)], |a, _| a
                .$m(ax, word_ptr(ebx + 8))),
        ]
    }};
}

#[test]
fn bits() {
    require_native!();
    let mut forms = bt_forms!(bt);
    forms.extend(bt_forms!(bts));
    forms.extend(bt_forms!(btr));
    forms.extend(bt_forms!(btc));
    forms.extend(bs_forms!(bsf));
    forms.extend(bs_forms!(bsr));
    forms.extend([
        form!("bswap eax", [r(EAX, 32)], |a, _| a.bswap(eax)),
        form!("bswap ebp", [r(EBP, 32)], |a, _| a.bswap(ebp)),
    ]);
    check("bits", &expand(&forms));
}

// ---- mov movzx movsx lea xchg xadd cmpxchg cmpxchg8b -------------------------------

#[test]
fn moves() {
    require_native!();
    let forms = vec![
        form!("mov eax,ecx", [r(ECX, 32)], |a, _| a.mov(eax, ecx)),
        form!("mov ax,cx", [r(ECX, 16)], |a, _| a.mov(ax, cx)),
        form!("mov ah,cl", [r(ECX, 8)], |a, _| a.mov(ah, cl)),
        form!("mov dl,bh", [hi(EBX)], |a, _| a.mov(dl, bh)),
        form!("mov [ebx+8],cx", [r(ECX, 16)], |a, _| a
            .mov(word_ptr(ebx + 8), cx)),
        form!("mov dh,[ebx+8]", [m(8)], |a, _| a
            .mov(dh, byte_ptr(ebx + 8))),
        form!("mov eax,imm", [imm()], |a, v| a.mov(eax, v)),
        form!("mov cx,imm", [imm()], |a, v| a.mov(cx, (v & 0xFFFF) as i32)),
        form!("mov ch,imm", [imm()], |a, v| a.mov(ch, (v & 0xFF) as i32)),
        form!("mov dword [ebx+8],imm", [imm()], |a, v| a
            .mov(dword_ptr(ebx + 8), v)),
        form!("mov word [ebx+8],imm", [imm()], |a, v| a
            .mov(word_ptr(ebx + 8), (v & 0xFFFF) as i32)),
        form!("mov byte [ebx+8],imm", [imm()], |a, v| a
            .mov(byte_ptr(ebx + 8), (v & 0xFF) as i32)),
        form!("movzx eax,cl", [r(ECX, 8)], |a, _| a.movzx(eax, cl)),
        form!("movzx eax,ch", [hi(ECX)], |a, _| a.movzx(eax, ch)),
        form!("movzx eax,cx", [r(ECX, 16)], |a, _| a.movzx(eax, cx)),
        form!("movzx dx,bh", [hi(EBX)], |a, _| a.movzx(dx, bh)),
        form!("movzx ax,cl", [r(ECX, 8)], |a, _| a.movzx(ax, cl)),
        form!("movzx eax,byte [ebx+8]", [m(8)], |a, _| a
            .movzx(eax, byte_ptr(ebx + 8))),
        form!("movzx eax,word [ebx+8]", [m(16)], |a, _| a
            .movzx(eax, word_ptr(ebx + 8))),
        form!("movzx cx,byte [ebx+8]", [m(8)], |a, _| a
            .movzx(cx, byte_ptr(ebx + 8))),
        form!("movzx ebx,byte [ebx+8]", [m(8)], |a, _| a
            .movzx(ebx, byte_ptr(ebx + 8))),
        form!("movsx eax,cl", [r(ECX, 8)], |a, _| a.movsx(eax, cl)),
        form!("movsx eax,ch", [hi(ECX)], |a, _| a.movsx(eax, ch)),
        form!("movsx eax,cx", [r(ECX, 16)], |a, _| a.movsx(eax, cx)),
        form!("movsx dx,bh", [hi(EBX)], |a, _| a.movsx(dx, bh)),
        form!("movsx ax,cl", [r(ECX, 8)], |a, _| a.movsx(ax, cl)),
        form!("movsx eax,byte [ebx+8]", [m(8)], |a, _| a
            .movsx(eax, byte_ptr(ebx + 8))),
        form!("movsx eax,word [ebx+8]", [m(16)], |a, _| a
            .movsx(eax, word_ptr(ebx + 8))),
        form!("movsx cx,byte [ebx+8]", [m(8)], |a, _| a
            .movsx(cx, byte_ptr(ebx + 8))),
        form!("lea eax,[ebx+ecx*4+8]", [r(ECX, 32)], |a, _| a
            .lea(eax, dword_ptr(ebx + ecx * 4 + 8))),
        form!("lea ecx,[ecx+ecx*8-0x80]", [r(ECX, 32)], |a, _| a
            .lea(ecx, dword_ptr(ecx + ecx * 8 - 0x80))),
        form!("lea ax,[ecx+0x1234]", [r(ECX, 32)], |a, _| a
            .lea(ax, word_ptr(ecx + 0x1234))),
        form!("lea edx,[0x00401000]", [r(ECX, 32)], |a, _| a
            .lea(edx, dword_ptr(0x0040_1000u32))),
        form!("lea esi,[ecx*2]", [r(ECX, 32)], |a, _| a
            .lea(esi, dword_ptr(ecx * 2))),
        form!("lea edi,fs:[ecx+4]", [r(ECX, 32)], |a, _| a
            .lea(edi, dword_ptr(ecx + 4).fs())),
        form!("xchg eax,ecx", [r(EAX, 32), r(ECX, 32)], |a, _| a
            .xchg(eax, ecx)),
        form!("xchg edx,ecx", [r(EDX, 32), r(ECX, 32)], |a, _| a
            .xchg(edx, ecx)),
        form!("xchg ax,cx", [r(EAX, 16), r(ECX, 16)], |a, _| a
            .xchg(ax, cx)),
        form!("xchg al,ch", [r(EAX, 8), hi(ECX)], |a, _| a.xchg(al, ch)),
        form!("xchg ah,bh", [hi(EAX), hi(EBX)], |a, _| a.xchg(ah, bh)),
        form!("xchg [ebx+8],ecx", [m(32), r(ECX, 32)], |a, _| a
            .xchg(dword_ptr(ebx + 8), ecx)),
        // 66 87 4B 08: xchg cx, [ebx+8] (register first).
        form!("xchg cx,[ebx+8]", [r(ECX, 16), m(16)], |a, _| a
            .db(&[0x66, 0x87, 0x4B, 0x08])),
        form!("xchg [ebx+8],dh", [m(8), hi(EDX)], |a, _| a
            .xchg(byte_ptr(ebx + 8), dh)),
        form!("xadd eax,ecx", [r(EAX, 32), r(ECX, 32)], |a, _| a
            .xadd(eax, ecx)),
        form!("xadd eax,eax", [r(EAX, 32)], |a, _| a.xadd(eax, eax)),
        form!("xadd ax,cx", [r(EAX, 16), r(ECX, 16)], |a, _| a
            .xadd(ax, cx)),
        form!("xadd al,cl", [r(EAX, 8), r(ECX, 8)], |a, _| a.xadd(al, cl)),
        form!("xadd ah,ch", [hi(EAX), hi(ECX)], |a, _| a.xadd(ah, ch)),
        form!("xadd [ebx+8],ecx", [m(32), r(ECX, 32)], |a, _| a
            .xadd(dword_ptr(ebx + 8), ecx)),
        form!("xadd [ebx+8],cx", [m(16), r(ECX, 16)], |a, _| a
            .xadd(word_ptr(ebx + 8), cx)),
        form!("xadd [ebx+8],dh", [m(8), hi(EDX)], |a, _| a
            .xadd(byte_ptr(ebx + 8), dh)),
    ];
    let srcs = [0x0BAD_F00D, 0xFFFF_FFFF];
    let mut xc = vec![
        form!(
            "cmpxchg ecx,edx",
            [r(EAX, 32), r(ECX, 32), with(r(EDX, 32), &srcs)],
            |a, _| a.cmpxchg(ecx, edx)
        ),
        form!("cmpxchg eax,ecx", [r(EAX, 32), r(ECX, 32)], |a, _| a
            .cmpxchg(eax, ecx)),
        form!(
            "cmpxchg cx,dx",
            [r(EAX, 16), r(ECX, 16), with(r(EDX, 16), &srcs)],
            |a, _| a.cmpxchg(cx, dx)
        ),
        form!(
            "cmpxchg cl,dl",
            [r(EAX, 8), r(ECX, 8), with(r(EDX, 8), &srcs)],
            |a, _| a.cmpxchg(cl, dl)
        ),
        form!(
            "cmpxchg ch,dh",
            [r(EAX, 8), hi(ECX), with(hi(EDX), &srcs)],
            |a, _| a.cmpxchg(ch, dh)
        ),
        form!(
            "cmpxchg [ebx+8],edx",
            [r(EAX, 32), m(32), with(r(EDX, 32), &srcs)],
            |a, _| a.cmpxchg(dword_ptr(ebx + 8), edx)
        ),
        form!(
            "cmpxchg [ebx+8],dx",
            [r(EAX, 16), m(16), with(r(EDX, 16), &srcs)],
            |a, _| a.cmpxchg(word_ptr(ebx + 8), dx)
        ),
        form!(
            "cmpxchg [ebx+8],dl",
            [r(EAX, 8), m(8), with(r(EDX, 8), &srcs)],
            |a, _| a.cmpxchg(byte_ptr(ebx + 8), dl)
        ),
    ];
    // cmpxchg [eax], edx: on failure EAX is loaded after the memory
    // write-back, which must use the old EAX.
    xc.push(form!(
        "cmpxchg [eax],edx",
        [
            with(r(EAX, 32), &[MEM]),
            with(m(32), &[MEM, 0, 0xFFFF_FFFF]),
            r(EDX, 32)
        ],
        |a, _| a.cmpxchg(dword_ptr(eax), edx)
    ));
    let mut cases = expand(&forms);
    cases.extend(expand(&xc));
    // cmpxchg8b: equal and unequal EDX:EAX against [ebx+8].
    let q = [
        0u64,
        1,
        0xFFFF_FFFF,
        0x1_0000_0000,
        0xFFFF_FFFF_FFFF_FFFF,
        0x1234_5678_9ABC_DEF0,
    ];
    for &mem in &q {
        for &acc in &q {
            let mut c = case_from_asm(&format!("cmpxchg8b [ebx+8] [{mem:#x},{acc:#x}]"), |a| {
                a.cmpxchg8b(qword_ptr(ebx + 8))
            });
            c.mem.push((MEM, mem.to_le_bytes().to_vec()));
            c.init.regs[EAX] = acc as u32;
            c.init.regs[EDX] = (acc >> 32) as u32;
            cases.push(c);
        }
    }
    check("moves", &cases);
}

// ---- setcc cmovcc -----------------------------------------------------------------------

/// The 32 combinations of CF PF ZF SF OF as EFLAGS bits.
fn flag_combos() -> impl Iterator<Item = u32> {
    (0..32u32).map(|k| {
        [0, 2, 6, 7, 11]
            .iter()
            .enumerate()
            .fold(0x2, |e, (b, &bit)| e | ((k >> b) & 1) << bit)
    })
}

macro_rules! cc_cases {
    ($out:ident, $($set:ident $cmov:ident),*) => {$(
        for fl in flag_combos() {
            let s = stringify!($set);
            let c = stringify!($cmov);
            let mut v: Vec<Case> = vec![
                case_from_asm(&format!("{s} al [{fl:#x}]"), |a| a.$set(al)),
                case_from_asm(&format!("{s} bh [{fl:#x}]"), |a| a.$set(bh)),
                case_from_asm(&format!("{s} [ebx+8] [{fl:#x}]"), |a| a.$set(byte_ptr(ebx + 8))),
                case_from_asm(&format!("{c} eax,ecx [{fl:#x}]"), |a| a.$cmov(eax, ecx)),
                case_from_asm(&format!("{c} ax,cx [{fl:#x}]"), |a| a.$cmov(ax, cx)),
                case_from_asm(&format!("{c} edx,[ebx+8] [{fl:#x}]"), |a| {
                    a.$cmov(edx, dword_ptr(ebx + 8))
                }),
                case_from_asm(&format!("{c} dx,[ebx+8] [{fl:#x}]"), |a| {
                    a.$cmov(dx, word_ptr(ebx + 8))
                }),
            ];
            for x in &mut v {
                x.init.eflags = fl;
            }
            $out.extend(v);
        }
    )*};
}

#[test]
fn conditions() {
    require_native!();
    let mut cases = Vec::new();
    cc_cases!(cases,
        seto cmovo, setno cmovno, setb cmovb, setae cmovae, sete cmove, setne cmovne,
        setbe cmovbe, seta cmova, sets cmovs, setns cmovns, setp cmovp, setnp cmovnp,
        setl cmovl, setge cmovge, setle cmovle, setg cmovg);
    assert_eq!(cases.len(), 16 * 32 * 7);
    check("conditions", &cases);
}

// ---- stack and flag instructions -------------------------------------------------------

/// Status and DF bits only (bit 1 set): values popfd may load in a test.
const EFLAGS_VALS: [u32; 10] = [
    0x002, 0x003, 0x006, 0x012, 0x042, 0x082, 0x402, 0x802, 0xCD7, 0x8C3,
];

fn at_esp(off: u32, bits: u32) -> (Slot, Vec<u32>) {
    (Slot::At(ESP_BASE.wrapping_add(off), bits), V.to_vec())
}

#[test]
fn stack() {
    require_native!();
    let frame = STACK + 0xE000;
    let forms = vec![
        form!("push eax", [r(EAX, 32)], |a, _| a.push(eax)),
        form!("push cx", [r(ECX, 16)], |a, _| a.push(cx)),
        form!("push esp", [], |a, _| a.push(esp)),
        form!("push sp", [], |a, _| a.push(sp)),
        form!("push imm32", [imm()], |a, v| a.push(v as i32)),
        // 66 68 iw / 66 6A ib: 16-bit pushes of an immediate.
        form!("push word imm16", [imm()], |a, v| a.db(&[
            0x66,
            0x68,
            v as u8,
            (v >> 8) as u8
        ])),
        form!("push word imm8", [imm()], |a, v| a
            .db(&[0x66, 0x6A, v as u8])),
        form!("push imm8", [imm()], |a, v| a.db(&[0x6A, v as u8])),
        form!("push dword [ebx+8]", [m(32)], |a, _| a
            .push(dword_ptr(ebx + 8))),
        form!("push word [ebx+8]", [m(16)], |a, _| a
            .push(word_ptr(ebx + 8))),
        form!("push dword [esp+4]", [at_esp(4, 32)], |a, _| a
            .push(dword_ptr(esp + 4))),
        form!("pop ecx", [at_esp(0, 32)], |a, _| a.pop(ecx)),
        form!("pop cx", [at_esp(0, 16)], |a, _| a.pop(cx)),
        form!("pop dword [ebx+8]", [at_esp(0, 32)], |a, _| a
            .pop(dword_ptr(ebx + 8))),
        form!("pop word [ebx+8]", [at_esp(0, 16)], |a, _| a
            .pop(word_ptr(ebx + 8))),
        form!("pop dword [esp+4]", [at_esp(0, 32)], |a, _| a
            .pop(dword_ptr(esp + 4))),
        form!("pop dword [esp]", [at_esp(0, 32)], |a, _| a
            .pop(dword_ptr(esp))),
        // pop esp: ESP is the popped value; keep it inside the stack page.
        form!(
            "pop esp",
            [with(
                at_esp(0, 32),
                &[STACK + 0x100, ESP_BASE, STACK + 0xFFF0]
            )],
            |a, _| a.pop(esp)
        ),
        form!("pushad", [r(EAX, 32), r(EBP, 32)], |a, _| a.pushad()),
        form!(
            "popad",
            [at_esp(0, 32), at_esp(12, 32), at_esp(28, 32)],
            |a, _| a.popad()
        ),
        form!("pushad; popad", [r(EDX, 32)], |a, _| {
            a.pushad()?;
            a.popad()
        }),
        form!(
            "leave",
            [
                with(r(EBP, 32), &[frame]),
                (Slot::At(frame, 32), V.to_vec())
            ],
            |a, _| a.leave()
        ),
        form!("enter 0x10,0", [r(EBP, 32)], |a, _| a.enter(0x10, 0)),
        form!("enter 0,0", [r(EBP, 32)], |a, _| a.enter(0, 0)),
        form!("enter 0x1234,0; leave", [r(EBP, 32)], |a, _| {
            a.enter(0x1234, 0)?;
            a.leave()
        }),
        form!(
            "pushfd; pop eax",
            [(Slot::Eflags, EFLAGS_VALS.to_vec())],
            |a, _| {
                a.pushfd()?;
                a.pop(eax)
            }
        ),
        form!(
            "push eax; popfd; pushfd; pop ecx",
            [with(r(EAX, 32), &EFLAGS_VALS)],
            |a, _| {
                a.push(eax)?;
                a.popfd()?;
                a.pushfd()?;
                a.pop(ecx)
            }
        ),
        form!(
            "push eax; popfd",
            [with(r(EAX, 32), &EFLAGS_VALS)],
            |a, _| {
                a.push(eax)?;
                a.popfd()
            }
        ),
        form!("lahf", [(Slot::Eflags, EFLAGS_VALS.to_vec())], |a, _| a
            .lahf()),
        form!("sahf", [hi(EAX)], |a, _| a.sahf()),
        form!("clc", [], |a, _| a.clc()),
        form!("stc", [], |a, _| a.stc()),
        form!("cmc", [], |a, _| a.cmc()),
        form!("std; cld", [], |a, _| {
            a.std()?;
            a.cld()
        }),
        form!("std", [], |a, _| a.std()),
        form!("std; pushfd; cld; pop eax", [], |a, _| {
            a.std()?;
            a.pushfd()?;
            a.cld()?;
            a.pop(eax)
        }),
    ];
    let mut cases = expand(&forms);
    // popfd loads NT (bit 14), which pushfd then shows.
    cases.push(case_from_asm("push 0x4002; popfd; pushfd; pop ecx", |a| {
        a.push(0x4002)?;
        a.popfd()?;
        a.pushfd()?;
        a.pop(ecx)
    }));
    // enter with nesting level 32 (= 0 after the hardware's mod 32).
    let mut c = case_from_bytes("enter 8,32", vec![0xC8, 0x08, 0x00, 0x20]);
    c.init.regs[EBP] = 0x1234_5678;
    cases.push(c);
    check("stack", &cases);
}

/// `enter size, L` with nesting levels L > 0 (SDM: push EBP; copy L-1
/// frame pointers from [EBP-4], [EBP-8], …; push the new frame pointer).
/// The enclosing frames' pointers are prepared below EBP; with EBP = ESP the
/// copies read slots the instruction itself has just pushed.
#[test]
fn enter_with_nesting() {
    require_native!();
    let frame = STACK + 0xE000;
    let mut cases = Vec::new();
    for level in [1u8, 2, 3, 5, 31, 33] {
        for size in [0u16, 0x18] {
            for base in [frame, ESP_BASE] {
                let name = format!("enter {size:#x},{level} ebp={base:#x}");
                let mut c =
                    case_from_bytes(&name, vec![0xC8, size as u8, (size >> 8) as u8, level]);
                c.init.regs[EBP] = base;
                if base == frame {
                    for k in 1..32u32 {
                        let v = 0xF00D_0000 | k;
                        c.mem.push((frame - 4 * k, v.to_le_bytes().to_vec()));
                    }
                }
                cases.push(c);
            }
        }
    }
    check("enter_with_nesting", &cases);
}

// ---- dead flags ----------------------------------------------------------------------------

/// Every family once more with all its flags dead (killed by a following
/// `sub edi, edi`): the lifted C must not compute them and must still
/// compile warning-free.
#[test]
fn dead_flags() {
    require_native!();
    type F = fn(&mut CodeAssembler) -> Result<(), IcedError>;
    let insts: Vec<(&str, F)> = vec![
        ("add", |a| a.add(eax, ecx)),
        ("adc", |a| a.adc(ax, cx)),
        ("sub", |a| a.sub(al, cl)),
        ("sbb", |a| a.sbb(eax, dword_ptr(ebx + 8))),
        ("cmp", |a| a.cmp(eax, ecx)),
        ("test", |a| a.test(ah, ch)),
        ("and", |a| a.and(eax, 0x1234)),
        ("or", |a| a.or(eax, ecx)),
        ("xor", |a| a.xor(cx, dx)),
        ("inc", |a| a.inc(eax)),
        ("dec", |a| a.dec(byte_ptr(ebx + 8))),
        ("neg", |a| a.neg(cx)),
        ("shl cl", |a| a.shl(eax, cl)),
        ("shr imm", |a| a.shr(eax, 3)),
        ("sar 1", |a| a.sar(dx, 1)),
        ("rol cl", |a| a.rol(al, cl)),
        ("rcr imm", |a| a.rcr(eax, 5)),
        ("shld cl", |a| a.shld(eax, edx, cl)),
        ("shrd imm", |a| a.shrd(ax, dx, 3)),
        ("mul", |a| a.mul(ecx)),
        ("imul", |a| a.imul_3(eax, ecx, 7)),
        ("bt", |a| a.bt(eax, ecx)),
        ("bts", |a| a.bts(eax, 3)),
        ("bsf", |a| a.bsf(eax, ecx)),
        ("bsr", |a| a.bsr(ax, cx)),
        ("xadd", |a| a.xadd(eax, ecx)),
        ("cmpxchg", |a| a.cmpxchg(ecx, edx)),
        ("cmpxchg8b", |a| a.cmpxchg8b(qword_ptr(ebx + 8))),
        ("sahf", |a| a.sahf()),
        ("clc", |a| a.clc()),
        ("stc", |a| a.stc()),
        ("cmc", |a| a.cmc()),
    ];
    let cases: Vec<Case> = insts
        .into_iter()
        .map(|(name, f)| {
            case_from_asm(&format!("{name}; sub edi,edi"), |a| {
                f(a)?;
                a.sub(edi, edi)
            })
        })
        .collect();
    check("dead_flags", &cases);
}

/// Compares whose only live flag is CF (read by a following `adc`, which
/// redefines the rest): the CF template needs no result, so the lifted C
/// must not compute one (fuzz-int seed=0xc0ffee #2743: `cmpxchg dh,ch;
/// adc di,dx` left `r` unused and failed to compile).
#[test]
fn only_cf_live() {
    require_native!();
    type F = fn(&mut CodeAssembler) -> Result<(), IcedError>;
    let insts: Vec<(&str, F)> = vec![
        ("cmpxchg dh,ch", |a| a.cmpxchg(dh, ch)),
        ("cmpxchg cx,si", |a| a.cmpxchg(cx, si)),
        ("cmpxchg ecx,edx", |a| a.cmpxchg(ecx, edx)),
        ("cmpxchg [ebx+8],edx", |a| {
            a.cmpxchg(dword_ptr(ebx + 8), edx)
        }),
        ("lock cmpxchg [ebx+8],dl", |a| {
            a.lock().cmpxchg(byte_ptr(ebx + 8), dl)
        }),
        ("cmp eax,ecx", |a| a.cmp(eax, ecx)),
        ("sub al,cl", |a| a.sub(al, cl)),
    ];
    let mut cases = Vec::new();
    for (name, f) in insts {
        for eax_eq in [false, true] {
            let mut c = case_from_asm(&format!("{name}; adc di,dx (eax=ecx: {eax_eq})"), |a| {
                f(a)?;
                a.adc(di, dx)
            });
            if eax_eq {
                // The compare succeeds for the register forms.
                c.init.regs[EAX] = c.init.regs[ECX];
            }
            cases.push(c);
        }
    }
    check("only_cf_live", &cases);
}
