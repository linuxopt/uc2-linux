use difftest::{
    Case, RunOpts, case_from_asm, native_available, run_cases, run_cases_stats, run_cases_with,
};
use iced_x86::code_asm::*;

/// Skips (passing, with a printed reason) only when `clang -m32` cannot link.
macro_rules! require_native {
    () => {
        if let Err(why) = native_available() {
            eprintln!("skipping: {why}");
            return;
        }
    };
}

fn assert_no_mismatches(cases: &[Case]) {
    let m = run_cases(cases);
    assert!(m.is_empty(), "{} mismatches:\n{m:#?}", m.len());
}

#[test]
fn basic_cases_match() {
    require_native!();
    let add = case_from_asm("add eax, ecx", |a| a.add(eax, ecx));
    assert_eq!(add.flags_mask, 0xCD5, "add defines every status flag");
    let cases = vec![
        case_from_asm("mov eax, ebx", |a| a.mov(eax, ebx)),
        case_from_asm("mov [ebx+8], ecx", |a| a.mov(dword_ptr(ebx + 8), ecx)),
        add,
        case_from_asm("nop", |a| a.nop()),
    ];
    assert_no_mismatches(&cases);
}

#[test]
fn operand_forms_match() {
    require_native!();
    let cases = vec![
        case_from_asm("mov ah, cl", |a| a.mov(ah, cl)),
        case_from_asm("mov dl, bh", |a| a.mov(dl, bh)),
        case_from_asm("mov si, di", |a| a.mov(si, di)),
        case_from_asm("mov [ebx+1], dh", |a| a.mov(byte_ptr(ebx + 1), dh)),
        case_from_asm("mov ax, [ebx+esi*4-8]", |a| {
            a.mov(esi, 3)?;
            a.mov(ax, word_ptr(ebx + esi * 4 - 8))
        }),
        case_from_asm("mov [0x00100010], 0x12345678", |a| {
            a.mov(dword_ptr(0x0010_0010u32), 0x1234_5678u32)
        }),
        case_from_asm("mov eax, [0x00100020]", |a| {
            a.mov(eax, dword_ptr(0x0010_0020u32))
        }),
        case_from_asm("mov [esp-4], ebp", |a| a.mov(dword_ptr(esp - 4), ebp)),
        case_from_asm("add al, cl", |a| a.add(al, cl)),
        case_from_asm("add ch, 0x90", |a| a.add(ch, 0x90)),
        case_from_asm("add ax, 0x7fff", |a| a.add(ax, 0x7fff)),
        case_from_asm("add eax, -1", |a| a.add(eax, -1)),
        case_from_asm("add byte [ebx+3], 0x80", |a| a.add(byte_ptr(ebx + 3), 0x80)),
        case_from_asm("add [ebx], eax; add eax, [ebx+4]", |a| {
            a.add(dword_ptr(ebx), eax)?;
            a.add(eax, dword_ptr(ebx + 4))
        }),
        case_from_asm("add eax, eax (overflow)", |a| {
            a.mov(eax, 0x8000_0000u32)?;
            a.add(eax, eax)
        }),
        case_from_asm("add al, 1 (signed overflow)", |a| {
            a.mov(al, 0x7f)?;
            a.add(al, 1)
        }),
        case_from_asm("add dh, 1 (carry, zero)", |a| {
            a.mov(dh, 0xff)?;
            a.add(dh, 1)
        }),
        case_from_asm("add ax, 1 (zero)", |a| {
            a.mov(eax, 0x1234_FFFFu32)?;
            a.add(ax, 1)
        }),
        case_from_asm("nop dword [eax+eax]", |a| a.nop_1(dword_ptr(eax + eax))),
    ];
    assert_no_mismatches(&cases);
}

#[test]
fn comparer_detects_a_corrupted_register() {
    require_native!();
    let case = case_from_asm("add eax, ecx (corrupted)", |a| a.add(eax, ecx));
    // Hand-built expectation for the native result.
    let r = case.init.regs;
    let want = r[0].wrapping_add(r[1]);
    let opts = RunOpts {
        corrupt_lifted_reg: Some((0, 0)),
    };
    let m = run_cases_with(std::slice::from_ref(&case), &opts);
    assert_eq!(m.len(), 1, "{m:#?}");
    assert_eq!(m[0].case, "add eax, ecx (corrupted)");
    assert_eq!(m[0].field, "EAX");
    assert_eq!(m[0].native, format!("{want:#010x}"));
    assert_eq!(m[0].lifted, format!("{:#010x}", want ^ 1));
    let shown = m[0].to_string();
    assert!(shown.contains("add eax, ecx (corrupted)") && shown.contains("EAX"));
}

#[test]
fn unimplemented_instruction_is_reported_not_fatal() {
    require_native!();
    let cases = vec![
        case_from_asm("imul eax, ecx", |a| a.imul_2(eax, ecx)),
        case_from_asm("nop", |a| a.nop()),
    ];
    let m = run_cases(&cases);
    assert_eq!(m.len(), 1, "{m:#?}");
    assert_eq!(m[0].case, "imul eax, ecx");
    assert_eq!(m[0].field, "status");
    assert!(m[0].lifted.contains("Imul"), "{:#?}", m[0]);
}

#[test]
fn case_init_is_deterministic_per_name() {
    let a = case_from_asm("x", |a| a.nop());
    let b = case_from_asm("x", |a| a.nop());
    let c = case_from_asm("y", |a| a.nop());
    assert_eq!(a.init.regs, b.init.regs);
    assert_ne!(a.init.regs, c.init.regs);
    assert_eq!(a.init.regs[3], 0x0010_8000, "EBX");
    assert_eq!(a.init.regs[4], 0x0020_F000, "ESP");
    assert_eq!(a.init.fcw(), 0x027F);
    assert_eq!(a.init.mxcsr(), 0x1F80);
    assert_eq!(a.init.eflags & 0x400, 0, "DF clear");
    assert_eq!(a.code, vec![0x90]);
}

#[test]
fn x87_and_sse_state_round_trips() {
    require_native!();
    // TOP = 3, ST(0..2) and ST(5) valid (physical 3, 4, 5 and 0), C1 and C3
    // set; MXCSR with round-toward-zero and the precision flag set.
    let mut c = case_from_asm("x87/SSE state round trip", |a| a.nop());
    c.init.set_fsw((3 << 11) | 0x4200);
    c.init.set_ftw(0b0011_1001);
    for i in 0..8 {
        let mut v = [0u8; 10];
        for (k, b) in v.iter_mut().enumerate() {
            *b = (0x11 * (i + 1) + k * 7) as u8;
        }
        c.init.set_st(i, v);
    }
    c.init.set_fcw(0x037F);
    c.init.set_mxcsr(0x7FA0);
    assert_no_mismatches(&[c]);
}

#[test]
fn native_fault_fails_unless_expected() {
    require_native!();
    // Guest address 0 is unmapped natively and PROT_NONE in the lifted
    // runner's reservation, so both sides fault on this load.
    let fault = case_from_asm("mov eax, [0]", |a| a.mov(eax, dword_ptr(0u32)));
    let m = run_cases(std::slice::from_ref(&fault));
    assert_eq!(m.len(), 1, "{m:#?}");
    assert_eq!(m[0].field, "native status");
    assert!(m[0].native.contains("SIGSEGV"), "{:#?}", m[0]);

    let expected = Case {
        expect_fault: true,
        ..fault
    };
    assert_no_mismatches(&[expected]);

    // An expected fault that does not happen is a mismatch too.
    let no_fault = Case {
        expect_fault: true,
        ..case_from_asm("nop (fault expected)", |a| a.nop())
    };
    let m = run_cases(&[no_fault]);
    assert_eq!(m.len(), 1, "{m:#?}");
    assert_eq!(m[0].field, "native status");
}

#[test]
fn fcw_reserved_bits_are_normalized() {
    require_native!();
    let mut c = case_from_asm("nop (FCW 0x003F)", |a| a.nop());
    c.init.set_fcw(0x003F);
    assert_no_mismatches(&[c]);
}

#[test]
fn twenty_thousand_cases_in_one_call() {
    require_native!();
    let cases: Vec<Case> = (0..20_000)
        .map(|k| case_from_asm(&format!("nop {k}"), |a| a.nop()))
        .collect();
    let t = std::time::Instant::now();
    let (m, stats) = run_cases_stats(&cases, &RunOpts::default());
    eprintln!("20000 cases: {:?}, {stats:?}", t.elapsed());
    assert!(
        m.is_empty(),
        "{} mismatches, first: {:#?}",
        m.len(),
        m.first()
    );
    const LIMIT: u64 = 50 << 20;
    assert!(stats.native_result_bytes < LIMIT, "{stats:?}");
    assert!(stats.lifted_result_bytes < LIMIT, "{stats:?}");
}
