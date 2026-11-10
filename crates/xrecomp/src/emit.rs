//! Writes a lifted [`Program`] out as sharded C files.
//!
//! Layout of the output directory:
//! - `shard_NNNN.c`: `#include <uc2rt/guest.h>`, the union of the callee
//!   prototypes of its functions (sorted, deduplicated), then the functions
//!   in address order. Functions are assigned to shards in address order.
//! - `functions.c`: prototypes of every function and the address-sorted
//!   `uc2_func_table` with `uc2_func_count`.
//! - `symbols.tsv`: `0x%08x<TAB>name` per function (profile name else
//!   `f_%08x`).
//! - `report.json`: counts, the unimplemented-instruction histogram, ...
//! - `cflags.txt`: [`crate::GENERATED_C_FLAGS`], one per line.
//!
//! Output is deterministic. Only files this module generates are removed
//! from an existing directory, and every file is written atomically.

use crate::GENERATED_C_FLAGS;
use crate::discover::{Function, Program};
use crate::lift::{LiftCtx, LiftError, lift_function, prototypes};
use serde::Serialize;
use std::collections::{BTreeMap, BTreeSet};
use std::fmt::Write as _;
use std::path::Path;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct EmitReport {
    pub functions: usize,
    pub shards: usize,
    /// Unsupported instructions by mnemonic (see [`LiftCtx::unimpl`]).
    pub unimpl: BTreeMap<String, u64>,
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
}

#[derive(Serialize)]
struct Report<'a> {
    bad_decodes: &'a [u32],
    blocks: usize,
    functions: usize,
    instructions: usize,
    rejected_seeds: usize,
    shards: usize,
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

fn write_atomic(path: &Path, data: &str) -> Result<(), EmitError> {
    let mut tmp = path.as_os_str().to_owned();
    tmp.push(".tmp");
    let tmp = std::path::PathBuf::from(tmp);
    std::fs::write(&tmp, data).map_err(io_err(&tmp))?;
    std::fs::rename(&tmp, path).map_err(io_err(path))
}

fn is_generated(name: &str) -> bool {
    (name.starts_with("shard_") && name.ends_with(".c"))
        || matches!(
            name,
            "functions.c" | "symbols.tsv" | "report.json" | "cflags.txt"
        )
}

/// One thread's lifted functions and its unimplemented-instruction counts.
type Chunk = (Vec<Result<String, EmitError>>, BTreeMap<String, u64>);

/// Lifts `funcs` on all cores. Each thread has its own [`LiftCtx`]; the
/// histograms are merged into `cx.unimpl`. Results are in input order.
fn lift_all(p: &Program, funcs: &[&Function], cx: &LiftCtx) -> Result<Vec<String>, EmitError> {
    let threads = std::thread::available_parallelism()
        .map_or(1, |n| n.get())
        .min(funcs.len().div_ceil(64).max(1));
    let chunk = funcs.len().div_ceil(threads).max(1);
    // `cx` itself is not Sync (RefCell); share its plain fields.
    let (thunk, slots, profile, check_ret) =
        (&cx.kernel_thunk, &cx.kernel_slots, cx.profile, cx.check_ret);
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
                        ..LiftCtx::default()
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
    if shard == 0 {
        return Err(EmitError::ZeroShard);
    }
    let funcs: Vec<&Function> = p.functions.values().collect();
    let texts = lift_all(p, &funcs, cx)?;

    std::fs::create_dir_all(out).map_err(io_err(out))?;
    for e in std::fs::read_dir(out).map_err(io_err(out))? {
        let e = e.map_err(io_err(out))?;
        if e.file_name().to_str().is_some_and(is_generated) && e.path().is_file() {
            std::fs::remove_file(e.path()).map_err(io_err(&e.path()))?;
        }
    }

    let mut shards = 0;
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
        shards += 1;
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
    let report = Report {
        bad_decodes: &p.bad_decodes,
        blocks: funcs.iter().map(|f| f.blocks.len()).sum(),
        functions: funcs.len(),
        instructions: funcs
            .iter()
            .flat_map(|f| f.blocks.values())
            .map(|b| b.insts.len())
            .sum(),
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

    Ok(EmitReport {
        functions: funcs.len(),
        shards,
        unimpl,
    })
}
