//! Differential testing of lifted code against the real CPU.
//!
//! A [`Case`] is a snippet of 32-bit guest code plus an initial CPU state and
//! memory. [`run_cases`] runs every case twice — natively in a `-m32`
//! process (`harness/native32.c`, `harness/native32_tramp.S`) and as C from
//! the lifter in a 64-bit process (`harness/lifted_main.c`) — and compares
//! GPRs, `EFLAGS & flags_mask`, the data and stack pages (the runners report
//! only changed dwords, minus [`Case::mem_ignore`]), x87 (FCW, TOP,
//! `FSW & fsw_mask`, tag byte, non-empty ST(i); MMX registers are the
//! x87 registers, so MMX state is compared through these), XMM0–7 and
//! MXCSR (the lifted side's exception flags are the host's). A native
//! fault fails the case unless [`Case::expect_fault`] is set, in which case
//! the lifted run must fault the same way.
//!
//! Layout: data page [`DATA`], stack page [`STACK`] (64 KiB each, patterned),
//! code at [`CODE`]; a case's [`CpuState::fs_base`] gives `fs:` its base
//! (natively an LDT segment, see [`fs_segment_available`]). All cases
//! share the code address; each distinct code is lifted once into a C
//! function `dt_fn_<n>` via
//! [`xrecomp::lift::lift_snippet_named`] (cases differing only in their
//! initial state share it), and one runner binary per call dispatches by
//! case index. Each case runs in a forked child, so a crash or
//! hang (10 s) is reported as a `status` mismatch for that case only.
//!
//! Module split: `case` (model, defaults, file formats), `compile` (building
//! runners into `target/difftest/<hash>/`), `compare` ([`Mismatch`]),
//! [`fuzz`] (random instruction sequences and shrinking).

mod case;
mod compare;
mod compile;
pub mod fuzz;

pub use case::{
    CODE, Case, CpuState, DATA, DEFAULT_FSW_MASK, PAGE, STACK, STATUS_FLAGS, case_from_asm,
    case_from_bytes, default_flags_mask,
};
pub use compare::Mismatch;
pub use compile::{fs_segment_available, native_available};

use std::collections::HashMap;
use std::path::Path;
use std::process::{Command, Output};
use xrecomp::lift::{LiftCtx, lift_snippet_named};

/// Options for [`run_cases_with`].
#[derive(Clone, Debug, Default)]
pub struct RunOpts {
    /// Flip bit 0 of register `.1` (EAX = 0 … EDI = 7) in the lifted result
    /// of case `.0`: proves the comparer can fail.
    pub corrupt_lifted_reg: Option<(usize, usize)>,
    /// Build the lifted runner under this directory instead of
    /// `target/difftest` (e.g. a scratch directory for one-off case sets,
    /// deleted afterwards).
    pub build_root: Option<std::path::PathBuf>,
    /// Test hook: append a C syntax error after the lifted function of the
    /// case with this name, so the lifted runner fails to build.
    pub break_c_of: Option<String>,
}

/// [`run_cases_with`] with default options.
pub fn run_cases(cases: &[Case]) -> Vec<Mismatch> {
    run_cases_with(cases, &RunOpts::default())
}

/// The C file of the cases' lifted functions plus the dispatch table, and
/// for each case a note naming any instructions the lifter left
/// unimplemented. Cases with identical code share one function.
fn generate_c(cases: &[Case], break_c_of: Option<&str>) -> (String, Vec<Option<String>>) {
    let mut c = String::from("#include <uc2rt/guest.h>\n\n");
    let mut fn_notes: Vec<Option<String>> = Vec::new();
    let mut by_code: HashMap<&[u8], usize> = HashMap::new();
    let mut table = Vec::with_capacity(cases.len());
    for case in cases {
        let f = *by_code.entry(&case.code).or_insert_with(|| {
            let f = fn_notes.len();
            let cx = LiftCtx::default();
            let body = lift_snippet_named(&case.code, CODE, &format!("dt_fn_{f}"), &cx)
                .unwrap_or_else(|e| panic!("case {:?}: lift failed: {e}", case.name));
            c += &format!("/* {} */\n{body}\n", case.name.replace("*/", "* /"));
            let unimpl = cx.unimpl.borrow();
            fn_notes.push((!unimpl.is_empty()).then(|| {
                let names: Vec<&str> = unimpl.keys().map(String::as_str).collect();
                format!("lifter emitted uc2_unimpl for {}", names.join(", "))
            }));
            f
        });
        table.push(f);
        if break_c_of == Some(case.name.as_str()) {
            c += "#error \"difftest: injected build failure\"\n";
        }
    }
    c += "const uc2_fn uc2dt_case_fns[] = {\n";
    for f in &table {
        c += &format!("  dt_fn_{f},\n");
    }
    c += &format!("}};\nconst uint32_t uc2dt_case_count = {};\n", cases.len());
    (c, table.iter().map(|&f| fn_notes[f].clone()).collect())
}

fn wait(what: &str, child: std::io::Result<std::process::Child>) -> Output {
    let out = child
        .and_then(|c| c.wait_with_output())
        .unwrap_or_else(|e| panic!("cannot run the {what} runner: {e}"));
    if !out.stderr.is_empty() {
        eprintln!(
            "difftest: {what} runner stderr:\n{}",
            String::from_utf8_lossy(&out.stderr)
        );
    }
    assert!(
        out.status.success(),
        "{what} runner failed ({})",
        out.status
    );
    out
}

fn spawn(bin: &Path, cases: &Path, results: &Path) -> std::io::Result<std::process::Child> {
    Command::new(bin)
        .arg(cases)
        .arg(results)
        .stdout(std::process::Stdio::piped())
        .stderr(std::process::Stdio::piped())
        .spawn()
}

/// Runs every case natively and lifted and returns all mismatches (empty if
/// they agree). Builds the runners once per call (cached by content hash).
/// Panics if a runner cannot be built or run — a harness or lifter bug, not
/// a mismatch.
pub fn run_cases_with(cases: &[Case], opts: &RunOpts) -> Vec<Mismatch> {
    run_cases_stats(cases, opts).0
}

/// Sizes of the files one [`run_cases_stats`] call exchanged with the runners.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct RunStats {
    pub case_file_bytes: u64,
    pub native_result_bytes: u64,
    pub lifted_result_bytes: u64,
}

/// [`run_cases_with`], also reporting file sizes.
pub fn run_cases_stats(cases: &[Case], opts: &RunOpts) -> (Vec<Mismatch>, RunStats) {
    try_run_cases_stats(cases, opts).unwrap_or_else(|e| panic!("{e}"))
}

/// [`run_cases_with`], but a lifted runner that fails to build (the lifted
/// C of these cases does not compile warning-free: a lifter bug) is an
/// `Err` with the compiler's message instead of a panic. Other harness
/// failures still panic.
pub fn try_run_cases_with(cases: &[Case], opts: &RunOpts) -> Result<Vec<Mismatch>, String> {
    try_run_cases_stats(cases, opts).map(|r| r.0)
}

fn try_run_cases_stats(
    cases: &[Case],
    opts: &RunOpts,
) -> Result<(Vec<Mismatch>, RunStats), String> {
    if cases.is_empty() {
        return Ok((Vec::new(), RunStats::default()));
    }
    let native = compile::native_runner().unwrap_or_else(|e| panic!("{e}"));
    let (cases_c, notes) = generate_c(cases, opts.break_c_of.as_deref());
    let lifted = compile::lifted_runner(&cases_c, opts.build_root.as_deref())?;

    let dir = lifted.parent().expect("runner directory");
    let tag = compile::unique("run");
    let input = dir.join(format!("{tag}.cases"));
    let (nres, lres) = (
        dir.join(format!("{tag}.native")),
        dir.join(format!("{tag}.lifted")),
    );
    let encoded = case::encode_cases(cases);
    compile::write_atomic(&input, &encoded).unwrap_or_else(|e| panic!("{e}"));
    let mut stats = RunStats {
        case_file_bytes: encoded.len() as u64,
        ..RunStats::default()
    };
    drop(encoded);
    let nchild = spawn(&native, &input, &nres);
    let lchild = spawn(&lifted, &input, &lres);
    wait("native", nchild);
    wait("lifted", lchild);
    let load = |p: &Path, what: &str| {
        let bytes = std::fs::read(p).unwrap_or_else(|e| panic!("cannot read {what} results: {e}"));
        let _ = std::fs::remove_file(p);
        let outcomes = case::decode_results(&bytes, cases.len())
            .unwrap_or_else(|| panic!("malformed {what} result file"));
        (outcomes, bytes.len() as u64)
    };
    let (n, nbytes) = load(&nres, "native");
    let (mut l, lbytes) = load(&lres, "lifted");
    stats.native_result_bytes = nbytes;
    stats.lifted_result_bytes = lbytes;
    let _ = std::fs::remove_file(&input);

    if let Some((k, r)) = opts.corrupt_lifted_reg {
        l[k].cpu.regs[r] ^= 1;
    }
    let m = cases
        .iter()
        .enumerate()
        .flat_map(|(k, c)| compare::compare(c, &n[k], &l[k], notes[k].as_deref()))
        .collect();
    Ok((m, stats))
}
