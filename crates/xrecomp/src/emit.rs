//! Writes a lifted [`Program`] out as sharded C files.
//!
//! Layout of the output directory:
//! - `shard_NNNN.c` (at most [`MAX_SHARDS`]; more is
//!   [`EmitError::TooManyShards`] before anything is written):
//!   `#include <uc2rt/guest.h>`, the union of the callee
//!   prototypes of its functions (sorted, deduplicated), then the functions
//!   in address order. Functions are assigned to shards in address order.
//! - `functions.c`: prototypes of every function and the address-sorted
//!   `uc2_func_table` with `uc2_func_count`.
//! - `symbols.tsv`: `0x%08x<TAB>name` per function (profile name else
//!   `f_%08x`).
//! - `report.json`: `abi_version` ([`crate::UC2RT_ABI_VERSION`]), counts,
//!   the unimplemented-instruction histogram, the
//!   whole-program checks ([`crate::checks`]) as `checks`: for each check
//!   `hits` (every address) and `unallowed` (those the profile's `[[allow]]`
//!   does not list), and `stale_allows` (allow entries that no longer hit),
//!   ...
//! - `cflags.txt`: [`crate::GENERATED_C_FLAGS`], one per line.
//!
//! Output is deterministic. Only files this module generates are removed
//! from an existing directory, and every file is written atomically.

use crate::GENERATED_C_FLAGS;
use crate::checks;
use crate::discover::{Function, Program};
use crate::lift::{LiftCtx, LiftError, flags_live_out, lift_function, prototypes};
use crate::liveness::{Flags, entry_live_ins};
use serde::Serialize;
use std::collections::{BTreeMap, BTreeSet};
use std::fmt::Write as _;
use std::path::Path;
use std::sync::atomic::{AtomicU64, Ordering};

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct EmitReport {
    pub functions: usize,
    pub shards: usize,
    /// Unsupported instructions by mnemonic (see [`LiftCtx::unimpl`]).
    pub unimpl: BTreeMap<String, u64>,
    /// Check hits the profile does not allowlist, by check.
    pub unallowed: BTreeMap<&'static str, Vec<u32>>,
    /// `[[allow]]` entries (check, address) that no longer hit.
    pub stale_allows: Vec<(String, u32)>,
}

#[derive(Debug, thiserror::Error)]
pub enum EmitError {
    #[error("cannot lift function {addr:#010x}: {source}")]
    Lift { addr: u32, source: LiftError },
    #[error("{path}: {source}")]
    Io {
        path: String,
        source: std::io::Error,
    },
    #[error("shard size must be at least 1")]
    ZeroShard,
    /// Shard files are named `shard_` + 4 digits.
    #[error("{shards} shards needed, at most {MAX_SHARDS}; use a larger shard size")]
    TooManyShards { shards: usize },
}

/// The most shard files `emit` writes, so every name is `shard_` + 4 digits
/// (`shard_0000.c` … `shard_9998.c`; R48).
pub const MAX_SHARDS: usize = 9999;

#[derive(Serialize)]
struct CheckReport<'a> {
    hits: &'a [u32],
    unallowed: &'a [u32],
}

#[derive(Serialize)]
struct StaleAllow<'a> {
    check: &'a str,
    addr: u32,
}

#[derive(Serialize)]
struct Report<'a> {
    abi_version: u32,
    bad_decodes: &'a [u32],
    blocks: usize,
    checks: BTreeMap<&'static str, CheckReport<'a>>,
    functions: usize,
    instructions: usize,
    /// Every kernel call with the pushes before it (see [`crate::callsites`]).
    kernel_call_sites: Vec<crate::callsites::CallSite>,
    rejected_seeds: usize,
    shards: usize,
    stale_allows: Vec<StaleAllow<'a>>,
    unimpl: &'a BTreeMap<String, u64>,
    xbe_sha1: &'a str,
    xrecomp_version: &'a str,
}

fn io_err(path: &Path) -> impl FnOnce(std::io::Error) -> EmitError + '_ {
    move |source| EmitError::Io {
        path: path.display().to_string(),
        source,
    }
}

/// Writes `data` to a uniquely named `<name>.<pid>.<n>.tmp` beside `path`
/// and renames it into place; the temp file never outlives a failure.
fn write_atomic(path: &Path, data: &str) -> Result<(), EmitError> {
    static N: AtomicU64 = AtomicU64::new(0);
    let mut tmp = path.as_os_str().to_owned();
    tmp.push(format!(
        ".{}.{}.tmp",
        std::process::id(),
        N.fetch_add(1, Ordering::Relaxed)
    ));
    let tmp = std::path::PathBuf::from(tmp);
    let r = std::fs::write(&tmp, data)
        .map_err(io_err(&tmp))
        .and_then(|()| std::fs::rename(&tmp, path).map_err(io_err(path)));
    if r.is_err() {
        let _ = std::fs::remove_file(&tmp);
    }
    r
}

/// Exactly the names `emit` writes: `shard_` + 4 digits + `.c`, `functions.c`,
/// `symbols.tsv`, `report.json`, `cflags.txt`.
fn is_final_name(name: &str) -> bool {
    let shard = name
        .strip_prefix("shard_")
        .and_then(|r| r.strip_suffix(".c"))
        .is_some_and(|d| d.len() == 4 && d.bytes().all(|b| b.is_ascii_digit()));
    shard
        || matches!(
            name,
            "functions.c" | "symbols.tsv" | "report.json" | "cflags.txt"
        )
}

/// A generated name or a leftover `<generated name>.<digits>.<digits>.tmp`.
fn is_generated(name: &str) -> bool {
    if is_final_name(name) {
        return true;
    }
    let Some(r) = name.strip_suffix(".tmp") else {
        return false;
    };
    let digits = |s: &str| !s.is_empty() && s.bytes().all(|b| b.is_ascii_digit());
    let mut it = r.rsplitn(3, '.');
    match (it.next(), it.next(), it.next()) {
        (Some(n), Some(pid), Some(base)) => digits(n) && digits(pid) && is_final_name(base),
        _ => false,
    }
}

/// One thread's lifted functions and its unimplemented-instruction counts.
type Chunk = (Vec<Result<String, EmitError>>, BTreeMap<String, u64>);

/// Lifts `funcs` on all cores with `entry_live` as every thread's
/// [`LiftCtx::entry_live`]. Each thread has its own [`LiftCtx`]; the
/// histograms are merged into `cx.unimpl`. Results are in input order.
fn lift_all(
    p: &Program,
    funcs: &[&Function],
    cx: &LiftCtx,
    entry_live: &BTreeMap<u32, Flags>,
    threads: Option<usize>,
) -> Result<Vec<String>, EmitError> {
    let threads = threads.unwrap_or_else(|| {
        std::thread::available_parallelism()
            .map_or(1, |n| n.get())
            .min(funcs.len().div_ceil(64).max(1))
    });
    let threads = threads.max(1);
    let chunk = funcs.len().div_ceil(threads).max(1);
    // `cx` itself is not Sync (RefCell); share its plain fields.
    // Exhaustive, so a new LiftCtx field cannot be silently dropped.
    let LiftCtx {
        kernel_thunk: thunk,
        kernel_slots: slots,
        profile,
        check_ret,
        entry_live: _,
        unimpl: _,
        eh,
    } = cx;
    let (profile, check_ret, entry_live) = (*profile, *check_ret, Some(entry_live));
    let results: Vec<Chunk> = std::thread::scope(|s| {
        let handles: Vec<_> = funcs
            .chunks(chunk)
            .map(|part| {
                s.spawn(move || {
                    let local = LiftCtx {
                        kernel_thunk: thunk.clone(),
                        kernel_slots: slots.clone(),
                        profile,
                        check_ret,
                        entry_live,
                        unimpl: Default::default(),
                        eh: eh.clone(),
                    };
                    let out = part
                        .iter()
                        .map(|f| {
                            lift_function(p, f, &local).map_err(|source| EmitError::Lift {
                                addr: f.start,
                                source,
                            })
                        })
                        .collect();
                    (out, local.unimpl.into_inner())
                })
            })
            .collect();
        handles
            .into_iter()
            .map(|h| h.join().expect("lift thread panicked"))
            .collect()
    });
    let mut all = Vec::with_capacity(funcs.len());
    let mut hist = cx.unimpl.borrow_mut();
    for (texts, h) in results {
        for (k, n) in h {
            *hist.entry(k).or_insert(0) += n;
        }
        for t in texts {
            all.push(t?);
        }
    }
    Ok(all)
}

/// Writes `p` to `out` in shards of `shard` functions. See the module docs.
pub fn emit(p: &Program, cx: &LiftCtx, out: &Path, shard: usize) -> Result<EmitReport, EmitError> {
    emit_with_threads(p, cx, out, shard, None)
}

/// [`emit`] with a forced lifting thread count (`None`: by core count).
/// The output does not depend on it.
pub fn emit_with_threads(
    p: &Program,
    cx: &LiftCtx,
    out: &Path,
    shard: usize,
    threads: Option<usize>,
) -> Result<EmitReport, EmitError> {
    if shard == 0 {
        return Err(EmitError::ZeroShard);
    }
    let funcs: Vec<&Function> = p.functions.values().collect();
    let shards = funcs.len().div_ceil(shard);
    if shards > MAX_SHARDS {
        return Err(EmitError::TooManyShards { shards });
    }
    let computed;
    let entry_live = match cx.entry_live {
        Some(m) => m,
        None => {
            computed = entry_live_ins(p, &|s| flags_live_out(cx.profile, s));
            &computed
        }
    };
    let texts = lift_all(p, &funcs, cx, entry_live, threads)?;

    std::fs::create_dir_all(out).map_err(io_err(out))?;
    for e in std::fs::read_dir(out).map_err(io_err(out))? {
        let e = e.map_err(io_err(out))?;
        if e.file_name().to_str().is_some_and(is_generated) && e.path().is_file() {
            std::fs::remove_file(e.path()).map_err(io_err(&e.path()))?;
        }
    }

    for (k, (fs, ts)) in funcs.chunks(shard).zip(texts.chunks(shard)).enumerate() {
        let protos: BTreeSet<String> = fs.iter().flat_map(|f| prototypes(p, f)).collect();
        let mut c = String::from("#include <uc2rt/guest.h>\n\n");
        for d in &protos {
            c += d;
            c += "\n";
        }
        for t in ts {
            c += "\n";
            c += t;
        }
        write_atomic(&out.join(format!("shard_{k:04}.c")), &c)?;
    }

    let mut fc = String::from("#include <uc2rt/guest.h>\n\n");
    for f in &funcs {
        let _ = writeln!(fc, "void f_{:08x}(GuestContext *ctx);", f.start);
    }
    fc += "\nconst UC2FuncEntry uc2_func_table[] = {\n";
    for f in &funcs {
        let _ = writeln!(fc, "  {{0x{0:08x}u, f_{0:08x}}},", f.start);
    }
    fc += "};\n";
    let _ = writeln!(fc, "const uint32_t uc2_func_count = {};", funcs.len());
    // C++ exception continuations (ABI 5); C has no empty arrays.
    fc += "\nconst uint32_t uc2_eh_continuations[] = {";
    if cx.eh.continuations.is_empty() {
        fc += "0";
    }
    for (k, a) in cx.eh.continuations.iter().enumerate() {
        let _ = write!(fc, "{}0x{a:08x}u", if k > 0 { ", " } else { "" });
    }
    fc += "};\n";
    let _ = writeln!(
        fc,
        "const uint32_t uc2_eh_continuation_count = {};",
        cx.eh.continuations.len()
    );
    // The guest.h this game was compiled against; the runtime refuses a mismatch (R6).
    fc += "const uint32_t uc2_game_abi_version = UC2RT_ABI_VERSION;\n";
    write_atomic(&out.join("functions.c"), &fc)?;

    let mut sym = String::new();
    for f in &funcs {
        let name = match cx.profile.and_then(|pr| pr.functions.get(&f.start)) {
            Some(fi) => fi.name.clone(),
            None => format!("f_{:08x}", f.start),
        };
        let _ = writeln!(sym, "0x{:08x}\t{name}", f.start);
    }
    write_atomic(&out.join("symbols.tsv"), &sym)?;

    let unimpl = cx.unimpl.borrow().clone();
    let mut hits = checks::run(p, entry_live, &|s| flags_live_out(cx.profile, s));
    // An exception continuation is entered by a non-local jump and is also
    // the fall-through of its own function's code: splitting there is meant.
    if let Some(h) = hits.get_mut(checks::FALLTHROUGH_SPLITS) {
        h.retain(|a| !cx.eh.continuations.contains(a));
    }
    let allow: BTreeSet<(&str, u32)> = cx
        .profile
        .map(|pr| {
            pr.allow
                .iter()
                .map(|a| (a.check.as_str(), a.addr))
                .collect()
        })
        .unwrap_or_default();
    let unallowed: BTreeMap<&'static str, Vec<u32>> = hits
        .iter()
        .map(|(&k, v)| {
            let u = v.iter().copied().filter(|&a| !allow.contains(&(k, a)));
            (k, u.collect())
        })
        .collect();
    let stale: Vec<(&str, u32)> = allow
        .iter()
        .copied()
        .filter(|(k, a)| !hits.get(k).is_some_and(|v| v.contains(a)))
        .collect();
    let report = Report {
        abi_version: crate::UC2RT_ABI_VERSION,
        bad_decodes: &p.bad_decodes,
        blocks: funcs.iter().map(|f| f.blocks.len()).sum(),
        checks: hits
            .iter()
            .map(|(&k, v)| {
                let r = CheckReport {
                    hits: v,
                    unallowed: &unallowed[k],
                };
                (k, r)
            })
            .collect(),
        stale_allows: stale
            .iter()
            .map(|&(check, addr)| StaleAllow { check, addr })
            .collect(),
        functions: funcs.len(),
        instructions: funcs
            .iter()
            .flat_map(|f| f.blocks.values())
            .map(|b| b.insts.len())
            .sum(),
        kernel_call_sites: crate::callsites::kernel_call_sites(p, &cx.kernel_slots),
        rejected_seeds: p.rejected_seeds,
        shards,
        unimpl: &unimpl,
        xbe_sha1: cx.profile.map_or("", |pr| pr.xbe_sha1.as_str()),
        xrecomp_version: env!("CARGO_PKG_VERSION"),
    };
    let json = serde_json::to_string_pretty(&report).expect("serialize") + "\n";
    write_atomic(&out.join("report.json"), &json)?;

    let flags: String = GENERATED_C_FLAGS.iter().map(|f| format!("{f}\n")).collect();
    write_atomic(&out.join("cflags.txt"), &flags)?;

    let stale_allows = stale.iter().map(|&(k, a)| (k.to_string(), a)).collect();
    let unallowed = unallowed
        .into_iter()
        .filter(|(_, v)| !v.is_empty())
        .collect();
    Ok(EmitReport {
        functions: funcs.len(),
        shards,
        unimpl,
        unallowed,
        stale_allows,
    })
}
