//! Differential tests of the string, atomic and `fs:` lifting (Task 12).
//! System instructions (cpuid, rdtsc, privileged ones) cannot run natively
//! in user mode or differ on the host; they are checked at text level in
//! `crates/xrecomp/tests/lift_system.rs`.

use difftest::{
    Case, DATA, case_from_asm, case_from_bytes, fs_segment_available, native_available, run_cases,
};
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

const EAX: usize = 0;
const ECX: usize = 1;
const EDX: usize = 2;
const EBX: usize = 3;
const ESI: usize = 6;
const EDI: usize = 7;
const DF: u32 = 0x400;

/// The 16 fixed input vectors.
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

// ---- string instructions ------------------------------------------------------

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Op {
    Movs,
    Stos,
    Lods,
    Cmps,
    Scas,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Prefix {
    None,
    Rep,
    Repe,
    Repne,
}

/// Source and destination buffers (ESI, EDI); ±400 bytes stay in the page.
const SRC: u32 = DATA + 0x1200;
const DST: u32 = DATA + 0x2200;
const COUNTS: [u32; 4] = [0, 1, 7, 100];
/// Elements written for compare scenarios (more than any count).
const N: u32 = 104;

fn emit(a: &mut CodeAssembler, p: Prefix, op: Op, w: u32) -> Result<(), IcedError> {
    match p {
        Prefix::None => {}
        Prefix::Rep => {
            let _ = a.rep();
        }
        Prefix::Repe => {
            let _ = a.repe();
        }
        Prefix::Repne => {
            let _ = a.repne();
        }
    }
    match (op, w) {
        (Op::Movs, 8) => a.movsb(),
        (Op::Movs, 16) => a.movsw(),
        (Op::Movs, _) => a.movsd(),
        (Op::Stos, 8) => a.stosb(),
        (Op::Stos, 16) => a.stosw(),
        (Op::Stos, _) => a.stosd(),
        (Op::Lods, 8) => a.lodsb(),
        (Op::Lods, 16) => a.lodsw(),
        (Op::Lods, _) => a.lodsd(),
        (Op::Cmps, 8) => a.cmpsb(),
        (Op::Cmps, 16) => a.cmpsw(),
        (Op::Cmps, _) => a.cmpsd(),
        (Op::Scas, 8) => a.scasb(),
        (Op::Scas, 16) => a.scasw(),
        (Op::Scas, _) => a.scasd(),
    }
}

fn mask(w: u32) -> u32 {
    if w == 32 { u32::MAX } else { (1 << w) - 1 }
}

/// Memory chunks putting `vals[j]` at the j-th element visited from `base`
/// (descending with DF).
fn elems(base: u32, df: bool, w: u32, vals: &[u32]) -> Vec<(u32, Vec<u8>)> {
    let size = w / 8;
    vals.iter()
        .enumerate()
        .map(|(j, &v)| {
            let off = j as u32 * size;
            let at = if df { base - off } else { base + off };
            (at, v.to_le_bytes()[..size as usize].to_vec())
        })
        .collect()
}

/// Distinct, sign-varied element values.
fn pattern(j: u32) -> u32 {
    j.wrapping_mul(0x9E37_79B1) ^ 0x5A5A_A5A5
}

fn string_case(
    op: Op,
    p: Prefix,
    w: u32,
    df: bool,
    count: u32,
    tag: &str,
    mem: Vec<(u32, Vec<u8>)>,
) -> Case {
    let name = format!("{p:?} {op:?}{w} df={} ecx={count} {tag}", df as u32);
    let mut c = case_from_asm(&name, |a| emit(a, p, op, w));
    c.init.regs[ESI] = SRC;
    c.init.regs[EDI] = DST;
    c.init.regs[ECX] = count;
    if df {
        c.init.eflags |= DF;
    }
    c.mem = mem;
    c
}

const WIDTHS: [u32; 3] = [8, 16, 32];

#[test]
fn movs_stos_lods() {
    require_native!();
    let mut cases = Vec::new();
    for op in [Op::Movs, Op::Stos, Op::Lods] {
        // F2 on movs/stos/lods acts as rep.
        for p in [Prefix::None, Prefix::Rep, Prefix::Repne] {
            for w in WIDTHS {
                for df in [false, true] {
                    for count in COUNTS {
                        if p == Prefix::Repne && count != 7 {
                            continue;
                        }
                        cases.push(string_case(op, p, w, df, count, "", Vec::new()));
                    }
                }
            }
        }
    }
    // rep stos of values whose bytes are all equal (the memset path) and
    // of values that only look so in their low byte.
    for fill in [
        0,
        u32::MAX,
        0x7F7F_7F7F,
        0x0000_0101,
        0x1111_1110,
        0x0101_0100,
    ] {
        for w in WIDTHS {
            for df in [false, true] {
                for count in [1, 100] {
                    let mut c = string_case(
                        Op::Stos,
                        Prefix::Rep,
                        w,
                        df,
                        count,
                        &format!("eax={fill:#x}"),
                        Vec::new(),
                    );
                    c.init.regs[EAX] = fill;
                    cases.push(c);
                }
            }
        }
    }
    check("movs_stos_lods", &cases);
}

/// `rep movs` whose buffers overlap: a forward copy with the destination
/// just above the source replicates the leading elements (not memmove).
#[test]
fn overlapping_rep_movs() {
    require_native!();
    let mut cases = Vec::new();
    let mid = DATA + 0x3000;
    for (w, df, delta) in [
        (8, false, 1i32),
        (8, false, 3),
        (8, false, -1),
        (8, true, -1),
        (8, true, 1),
        (16, false, 1),
        (16, false, 2),
        (16, false, -3),
        (16, true, -2),
        (32, false, 1),
        (32, false, 4),
        (32, false, 5),
        (32, false, -2),
        (32, true, -4),
        (32, true, -1),
        (32, true, 2),
    ] {
        for count in [7, 100] {
            let mut c = string_case(
                Op::Movs,
                Prefix::Rep,
                w,
                df,
                count,
                &format!("overlap {delta:+}"),
                Vec::new(),
            );
            c.init.regs[ESI] = mid;
            c.init.regs[EDI] = mid.wrapping_add(delta as u32);
            cases.push(c);
        }
    }
    check("overlapping_rep_movs", &cases);
}

#[test]
fn cmps() {
    require_native!();
    let mut cases = Vec::new();
    for w in WIDTHS {
        let m = mask(w);
        let src: Vec<u32> = (0..N).map(|j| pattern(j) & m).collect();
        // (tag, destination values)
        let scenarios: Vec<(&str, Vec<u32>)> = vec![
            ("equal", src.clone()),
            (
                "differ at 3 (above)",
                src.iter()
                    .enumerate()
                    .map(|(j, &v)| if j == 3 { v.wrapping_add(0x81) & m } else { v })
                    .collect(),
            ),
            (
                "differ at 3 (below)",
                src.iter()
                    .enumerate()
                    .map(|(j, &v)| if j == 3 { v.wrapping_sub(0x81) & m } else { v })
                    .collect(),
            ),
            (
                "differ at 0",
                src.iter()
                    .enumerate()
                    .map(|(j, &v)| if j == 0 { v ^ (m >> 1) ^ 1 } else { v })
                    .collect(),
            ),
            (
                "equal only at 3",
                src.iter()
                    .enumerate()
                    .map(|(j, &v)| if j == 3 { v } else { v ^ 0x5A })
                    .collect(),
            ),
        ];
        for (tag, dst) in &scenarios {
            for p in [Prefix::None, Prefix::Repe, Prefix::Repne] {
                for df in [false, true] {
                    for count in COUNTS {
                        let mut mem = elems(SRC, df, w, &src);
                        mem.extend(elems(DST, df, w, dst));
                        cases.push(string_case(Op::Cmps, p, w, df, count, tag, mem));
                    }
                }
            }
        }
    }
    check("cmps", &cases);
}

#[test]
fn scas() {
    require_native!();
    let mut cases = Vec::new();
    for w in WIDTHS {
        let m = mask(w);
        let x = 0xC3A5_7E81 & m;
        let scenarios: Vec<(&str, Vec<u32>)> = vec![
            (
                "found at 3",
                (0..N)
                    .map(|j| if j == 3 { x } else { x ^ (pattern(j) | 1) & m })
                    .collect(),
            ),
            (
                "not found",
                (0..N).map(|j| (x ^ (pattern(j) | 1)) & m).collect(),
            ),
            ("all equal", vec![x; N as usize]),
            (
                "found at 0",
                (0..N)
                    .map(|j| if j == 0 { x } else { x.wrapping_add(j) & m })
                    .collect(),
            ),
        ];
        for (tag, dst) in &scenarios {
            for p in [Prefix::None, Prefix::Repe, Prefix::Repne] {
                for df in [false, true] {
                    for count in COUNTS {
                        let mut c =
                            string_case(Op::Scas, p, w, df, count, tag, elems(DST, df, w, dst));
                        c.init.regs[EAX] = (c.init.regs[EAX] & !m) | x;
                        cases.push(c);
                    }
                }
            }
        }
    }
    check("scas", &cases);
}

// ---- lock-prefixed instructions and xchg with memory --------------------------

/// Every memory operand is `[ebx+8]`.
const MEM: u32 = DATA + 0x8000 + 8;

type Emit = fn(&mut CodeAssembler, u32) -> Result<(), IcedError>;

/// An atomic form: `bits` of `[ebx+8]` from each vector, ECX = v and EDX =
/// v << 8 (for `dh`) and the immediate v for each source vector in `srcs`
/// (`None`: the form has no source), CF 0 and 1.
struct AForm {
    name: String,
    bits: u32,
    srcs: Option<Vec<u32>>,
    emit: Emit,
}

macro_rules! aform {
    ($name:expr, $bits:expr, $srcs:expr, |$a:ident, $v:pat_param| $body:expr) => {
        AForm {
            name: $name.to_string(),
            bits: $bits,
            srcs: $srcs,
            emit: |$a: &mut CodeAssembler, $v: u32| $body,
        }
    };
}

fn acase(name: &str, f: &AForm, vm: u32, vs: u32, cf: u32) -> Case {
    let mut c = case_from_asm(name, |a| (f.emit)(a, vs));
    c.mem.push((
        MEM,
        (vm as u64).to_le_bytes()[..f.bits as usize / 8].to_vec(),
    ));
    c.init.regs[ECX] = vs;
    c.init.regs[EDX] = vs << 8;
    c.init.eflags = (c.init.eflags & !1) | cf;
    c
}

fn expand(forms: &[AForm]) -> Vec<Case> {
    let mut out = Vec::new();
    for f in forms {
        let srcs = f.srcs.clone().unwrap_or(vec![0]);
        for vm in V {
            for &vs in &srcs {
                for cf in 0..2 {
                    let name = format!("{} [{vm:#x},{vs:#x}] cf={cf}", f.name);
                    out.push(acase(&name, f, vm, vs, cf));
                }
            }
        }
    }
    out
}

fn all() -> Option<Vec<u32>> {
    Some(V.to_vec())
}

macro_rules! lock_binary {
    ($m:ident) => {{
        let n = stringify!($m);
        vec![
            aform!(format!("lock {n} [ebx+8],ecx"), 32, all(), |a, _| a
                .lock()
                .$m(dword_ptr(ebx + 8), ecx)),
            aform!(format!("lock {n} [ebx+8],cx"), 16, all(), |a, _| a
                .lock()
                .$m(word_ptr(ebx + 8), cx)),
            aform!(format!("lock {n} [ebx+8],cl"), 8, all(), |a, _| a
                .lock()
                .$m(byte_ptr(ebx + 8), cl)),
            aform!(format!("lock {n} [ebx+8],dh"), 8, all(), |a, _| a
                .lock()
                .$m(byte_ptr(ebx + 8), dh)),
            aform!(format!("lock {n} dword [ebx+8],imm"), 32, all(), |a, v| a
                .lock()
                .$m(dword_ptr(ebx + 8), v as i32)),
            aform!(format!("lock {n} word [ebx+8],imm"), 16, all(), |a, v| a
                .lock()
                .$m(word_ptr(ebx + 8), (v & 0xFFFF) as i32)),
            aform!(format!("lock {n} byte [ebx+8],imm"), 8, all(), |a, v| a
                .lock()
                .$m(byte_ptr(ebx + 8), (v & 0xFF) as i32)),
        ]
    }};
}

macro_rules! lock_unary {
    ($m:ident) => {{
        let n = stringify!($m);
        vec![
            aform!(format!("lock {n} dword [ebx+8]"), 32, None, |a, _| a
                .lock()
                .$m(dword_ptr(ebx + 8))),
            aform!(format!("lock {n} word [ebx+8]"), 16, None, |a, _| a
                .lock()
                .$m(word_ptr(ebx + 8))),
            aform!(format!("lock {n} byte [ebx+8]"), 8, None, |a, _| a
                .lock()
                .$m(byte_ptr(ebx + 8))),
        ]
    }};
}

#[test]
fn lock_arith() {
    require_native!();
    let mut forms = lock_binary!(add);
    forms.extend(lock_binary!(adc));
    forms.extend(lock_binary!(sub));
    forms.extend(lock_binary!(sbb));
    check("lock_arith", &expand(&forms));
}

#[test]
fn lock_logic_and_unary() {
    require_native!();
    let mut forms = lock_binary!(and);
    forms.extend(lock_binary!(or));
    forms.extend(lock_binary!(xor));
    forms.extend(lock_unary!(inc));
    forms.extend(lock_unary!(dec));
    forms.extend(lock_unary!(neg));
    forms.extend(lock_unary!(not));
    check("lock_logic_and_unary", &expand(&forms));
}

/// Register bit offsets that keep `[ebx+8]`'s selected word in the page.
const BIT_OFFSETS: [u32; 16] = [
    0,
    1,
    7,
    15,
    16,
    17,
    31,
    32,
    33,
    63,
    100,
    0x7FF,
    0xFFFF_FFFF,
    0xFFFF_FFF8,
    0xFFFF_FFDF,
    0xFFFF_8000,
];

macro_rules! lock_bt {
    ($m:ident) => {{
        let n = stringify!($m);
        let offs = || Some(BIT_OFFSETS.to_vec());
        vec![
            aform!(format!("lock {n} [ebx+8],ecx"), 32, offs(), |a, _| a
                .lock()
                .$m(dword_ptr(ebx + 8), ecx)),
            aform!(format!("lock {n} [ebx+8],cx"), 16, offs(), |a, _| a
                .lock()
                .$m(word_ptr(ebx + 8), cx)),
            aform!(format!("lock {n} dword [ebx+8],imm"), 32, offs(), |a, v| a
                .lock()
                .$m(dword_ptr(ebx + 8), (v & 0xFF) as i32)),
            aform!(format!("lock {n} word [ebx+8],imm"), 16, offs(), |a, v| a
                .lock()
                .$m(word_ptr(ebx + 8), (v & 0xFF) as i32)),
        ]
    }};
}

#[test]
fn lock_exchange_and_bits() {
    require_native!();
    let mut forms = vec![
        aform!("lock xadd [ebx+8],ecx", 32, all(), |a, _| a
            .lock()
            .xadd(dword_ptr(ebx + 8), ecx)),
        aform!("lock xadd [ebx+8],cx", 16, all(), |a, _| a
            .lock()
            .xadd(word_ptr(ebx + 8), cx)),
        aform!("lock xadd [ebx+8],cl", 8, all(), |a, _| a
            .lock()
            .xadd(byte_ptr(ebx + 8), cl)),
        aform!("lock xadd [ebx+8],dh", 8, all(), |a, _| a
            .lock()
            .xadd(byte_ptr(ebx + 8), dh)),
        aform!("xchg [ebx+8],ecx", 32, all(), |a, _| a
            .xchg(dword_ptr(ebx + 8), ecx)),
        aform!("lock xchg [ebx+8],ecx", 32, all(), |a, _| a
            .lock()
            .xchg(dword_ptr(ebx + 8), ecx)),
        aform!("xchg [ebx+8],cx", 16, all(), |a, _| a
            .xchg(word_ptr(ebx + 8), cx)),
        aform!("xchg [ebx+8],cl", 8, all(), |a, _| a
            .xchg(byte_ptr(ebx + 8), cl)),
        aform!("xchg [ebx+8],dh", 8, all(), |a, _| a
            .xchg(byte_ptr(ebx + 8), dh)),
    ];
    forms.extend(lock_bt!(bts));
    forms.extend(lock_bt!(btr));
    forms.extend(lock_bt!(btc));
    let mut cases = expand(&forms);
    // The memory operand's address uses the register that is written.
    for vm in V {
        for (name, code) in [
            ("lock xadd [eax],eax", vec![0xF0, 0x0F, 0xC1, 0x00]),
            ("xchg [eax],eax", vec![0x87, 0x00]),
            ("lock add [eax],eax", vec![0xF0, 0x01, 0x00]),
        ] {
            let mut c = case_from_bytes(&format!("{name} [{vm:#x}]"), code);
            c.init.regs[EAX] = DATA + 0x100;
            c.mem.push((DATA + 0x100, vm.to_le_bytes().to_vec()));
            cases.push(c);
        }
    }
    check("lock_exchange_and_bits", &cases);
}

#[test]
fn lock_cmpxchg() {
    require_native!();
    let mut cases = Vec::new();
    for (bits, name, emit) in [
        (
            32u32,
            "lock cmpxchg [ebx+8],edx",
            (|a| a.lock().cmpxchg(dword_ptr(ebx + 8), edx))
                as fn(&mut CodeAssembler) -> Result<(), IcedError>,
        ),
        (16, "lock cmpxchg [ebx+8],dx", |a| {
            a.lock().cmpxchg(word_ptr(ebx + 8), dx)
        }),
        (8, "lock cmpxchg [ebx+8],dl", |a| {
            a.lock().cmpxchg(byte_ptr(ebx + 8), dl)
        }),
        (8, "lock cmpxchg [ebx+8],ah", |a| {
            a.lock().cmpxchg(byte_ptr(ebx + 8), ah)
        }),
    ] {
        let m = mask(bits);
        for vm in V {
            for vs in V {
                for acc in [vm, vm ^ 1, 0, 0x8000_0000] {
                    let mut c = case_from_asm(&format!("{name} [{vm:#x},{vs:#x},{acc:#x}]"), emit);
                    c.mem
                        .push((MEM, (vm as u64).to_le_bytes()[..bits as usize / 8].to_vec()));
                    c.init.regs[EDX] = vs;
                    c.init.regs[EAX] = (c.init.regs[EAX] & !m) | (acc & m);
                    cases.push(c);
                }
            }
        }
    }
    // On failure EAX is loaded after the address was computed from it.
    for vm in V {
        let mut c = case_from_bytes(
            &format!("lock cmpxchg [eax],edx [{vm:#x}]"),
            vec![0xF0, 0x0F, 0xB1, 0x10],
        );
        c.init.regs[EAX] = DATA + 0x100;
        c.mem.push((DATA + 0x100, vm.to_le_bytes().to_vec()));
        cases.push(c);
    }
    // cmpxchg8b: equal and unequal EDX:EAX against [esi+8].
    for mem in [0u64, 0x8000_0000_0000_0001, 0xDEAD_BEEF_1234_5678, u64::MAX] {
        for acc in [mem, mem ^ 1, mem ^ (1 << 40), 0] {
            let mut c = case_from_asm(
                &format!("lock cmpxchg8b [esi+8] [{mem:#x},{acc:#x}]"),
                |a| a.lock().cmpxchg8b(qword_ptr(esi + 8)),
            );
            c.init.regs[ESI] = DATA + 0x400;
            c.mem.push((DATA + 0x408, mem.to_le_bytes().to_vec()));
            c.init.regs[EAX] = acc as u32;
            c.init.regs[EDX] = (acc >> 32) as u32;
            cases.push(c);
        }
    }
    check("lock_cmpxchg", &cases);
}

// ---- fs: -------------------------------------------------------------------------

#[test]
fn fs_segment() {
    require_native!();
    if let Err(why) = fs_segment_available() {
        eprintln!("skipping: {why}");
        return;
    }
    let fs_base = DATA + 0x8000;
    let mut cases = vec![
        case_from_asm("mov eax, fs:[4]", |a| a.mov(eax, dword_ptr(4).fs())),
        case_from_asm("mov fs:[8], ecx", |a| a.mov(dword_ptr(8).fs(), ecx)),
        case_from_asm("add dx, fs:[ecx*4+0x10]", |a| {
            a.mov(ecx, 3)?;
            a.add(dx, word_ptr(ecx * 4 + 0x10).fs())
        }),
        case_from_asm("lock inc dword fs:[eax+8]", |a| {
            a.xor(eax, eax)?;
            a.lock().inc(dword_ptr(eax + 8).fs())
        }),
        // 64 AD: lods eax, fs:[esi]; 64 F3 A4: rep movs es:[edi], fs:[esi].
        {
            let mut c = case_from_bytes("lods eax, fs:[esi]", vec![0x64, 0xAD]);
            c.init.regs[ESI] = 0x10;
            c
        },
        {
            let mut c = case_from_bytes("rep movsb es:[edi], fs:[esi]", vec![0x64, 0xF3, 0xA4]);
            c.init.regs[ESI] = 0x20;
            c.init.regs[EDI] = DATA + 0x100;
            c.init.regs[ECX] = 7;
            c
        },
        {
            let mut c = case_from_bytes("cmpsd fs:[esi], es:[edi]", vec![0x64, 0xA7]);
            c.init.regs[ESI] = 0x30;
            c.init.regs[EDI] = fs_base + 0x30;
            c
        },
        // 64 D7: xlat fs:[ebx].
        {
            let mut c = case_from_bytes("xlatb fs:", vec![0x64, 0xD7]);
            c.init.regs[EBX] = 0x40;
            c.init.regs[EAX] = 0x1234_56F1;
            c
        },
    ];
    for c in &mut cases {
        c.init.fs_base = fs_base;
    }
    check("fs_segment", &cases);
}

// ---- xlatb -----------------------------------------------------------------------

/// `xlatb` (D7): AL = [EBX + zero-extended AL]; the rest of EAX is kept.
#[test]
fn xlatb() {
    require_native!();
    let mut cases = Vec::new();
    for base in [DATA + 0x8000, DATA + 0x10, DATA + 0xFF00] {
        for v in V {
            let mut c = case_from_bytes(&format!("xlatb ebx={base:#x} eax={v:#x}"), vec![0xD7]);
            c.init.regs[EBX] = base;
            c.init.regs[EAX] = v;
            cases.push(c);
        }
    }
    // Explicit ds: and a translation of a byte the code just stored.
    cases.push(case_from_bytes("ds: xlatb", vec![0x3E, 0xD7]));
    cases.push(case_from_asm(
        "mov [ebx+0x85], cl; mov al, 0x85; xlatb",
        |a| {
            a.mov(byte_ptr(ebx + 0x85), cl)?;
            a.mov(al, 0x85)?;
            a.xlatb()
        },
    ));
    check("xlatb", &cases);
}
