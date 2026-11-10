//! Random instruction-sequence fuzzing (Task 15): `random_cases` /
//! `random_fp_cases` from `difftest::fuzz`, seed from `$DIFFTEST_SEED`
//! (decimal or `0x` hex) or 0xC0FFEE. On failure, every failing case (up to
//! a limit) is shrunk and printed with its seed and listing. `fuzz::run` is
//! `run_cases` in 8 parallel chunks built in a scratch directory.

use difftest::fuzz::{Stream, failure_report, random_cases, random_fp_cases, run};
use difftest::native_available;

macro_rules! require_native {
    () => {
        if let Err(why) = native_available() {
            eprintln!("skipping: {why}");
            return;
        }
    };
}

fn seed() -> u64 {
    let Ok(s) = std::env::var("DIFFTEST_SEED") else {
        return 0xC0FFEE;
    };
    let s = s.trim();
    let parsed = match s.strip_prefix("0x").or_else(|| s.strip_prefix("0X")) {
        Some(hex) => u64::from_str_radix(hex, 16),
        None => s.parse(),
    };
    parsed.unwrap_or_else(|e| panic!("DIFFTEST_SEED={s:?}: {e}"))
}

fn fuzz(stream: Stream, n: usize) {
    let seed = seed();
    let t = std::time::Instant::now();
    let cases = match stream {
        Stream::Int => random_cases(seed, n),
        Stream::Fp => random_fp_cases(seed, n),
    };
    let generated = t.elapsed();
    let m = run(&cases);
    eprintln!(
        "{stream:?} seed {seed:#x}: {} cases, generated in {generated:?}, run in {:?}",
        cases.len(),
        t.elapsed() - generated
    );
    if !m.is_empty() {
        panic!("{}", failure_report(stream, seed, &m));
    }
}

#[test]
fn fuzz_int() {
    require_native!();
    fuzz(Stream::Int, 20_000);
}

#[test]
fn fuzz_fp() {
    require_native!();
    fuzz(Stream::Fp, 10_000);
}
