//! Building the two runners into `target/difftest/<hash-of-inputs>/`.
//!
//! Every path is passed to clang as its own argument (the checkout path has
//! spaces, commas and parentheses). Outputs are built under a unique
//! temporary name and renamed into place, so concurrent tests sharing a
//! directory never see a partial file.

use sha1::{Digest, Sha1};
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::OnceLock;
use std::sync::atomic::{AtomicU64, Ordering};

/// Exact flags for generated C (the lifted runner and its runtime stub).
pub(crate) const GENERATED_C_FLAGS: &[&str] = &[
    "-std=c11",
    "-O1",
    "-fPIC",
    "-fno-strict-aliasing",
    "-fwrapv",
    "-ffp-model=strict",
    "-mno-red-zone",
];
const WARN_FLAGS: &[&str] = &["-Wall", "-Wextra", "-Werror"];
/// The native runner: 32-bit and non-PIE (the trampoline addresses its
/// globals absolutely).
const NATIVE_FLAGS: &[&str] = &["-m32", "-O1", "-no-pie", "-fno-pic"];

fn workspace() -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR")).join("..").join("..")
}

fn harness(name: &str) -> PathBuf {
    Path::new(env!("CARGO_MANIFEST_DIR"))
        .join("harness")
        .join(name)
}

fn runtime(rel: &str) -> PathBuf {
    workspace().join("runtime").join(rel)
}

/// `$CARGO_TARGET_DIR` (relative to the workspace if relative), else the
/// workspace's `target`.
pub(crate) fn target_dir() -> PathBuf {
    match std::env::var_os("CARGO_TARGET_DIR") {
        Some(d) if Path::new(&d).is_absolute() => PathBuf::from(d),
        Some(d) => workspace().join(d),
        None => workspace().join("target"),
    }
}

/// A name no other thread or process uses at the same time.
pub(crate) fn unique(stem: &str) -> String {
    static N: AtomicU64 = AtomicU64::new(0);
    format!(
        "{stem}-{}-{}",
        std::process::id(),
        N.fetch_add(1, Ordering::Relaxed)
    )
}

fn read(p: &Path) -> Result<Vec<u8>, String> {
    std::fs::read(p).map_err(|e| format!("cannot read {}: {e}", p.display()))
}

/// `target/difftest/<sha1 of parts>` (created).
fn dir_for(parts: &[&[u8]]) -> Result<PathBuf, String> {
    dir_in(&target_dir().join("difftest"), parts)
}

/// `root/<sha1 of parts>` (created).
fn dir_in(root: &Path, parts: &[&[u8]]) -> Result<PathBuf, String> {
    let mut h = Sha1::new();
    for p in parts {
        h.update((p.len() as u64).to_le_bytes());
        h.update(p);
    }
    let hex: String = h.finalize()[..8]
        .iter()
        .map(|b| format!("{b:02x}"))
        .collect();
    let d = root.join(hex);
    std::fs::create_dir_all(&d).map_err(|e| format!("cannot create {}: {e}", d.display()))?;
    Ok(d)
}

/// Writes `bytes` to `path` atomically.
pub(crate) fn write_atomic(path: &Path, bytes: &[u8]) -> Result<(), String> {
    let tmp = path.with_file_name(unique(".tmp"));
    std::fs::write(&tmp, bytes).map_err(|e| format!("cannot write {}: {e}", tmp.display()))?;
    std::fs::rename(&tmp, path).map_err(|e| format!("cannot rename to {}: {e}", path.display()))
}

/// Links `out` with `clang args... -o tmp`, unless it already exists.
fn clang(out: &Path, args: &[&std::ffi::OsStr]) -> Result<(), String> {
    if out.exists() {
        return Ok(());
    }
    let tmp = out.with_file_name(unique(".tmp-bin"));
    let res = Command::new("clang")
        .args(args)
        .arg("-o")
        .arg(&tmp)
        .output()
        .map_err(|e| format!("cannot run clang: {e}"))?;
    if !res.status.success() {
        let _ = std::fs::remove_file(&tmp);
        return Err(format!(
            "clang failed building {} ({}):\n{}",
            out.display(),
            res.status,
            String::from_utf8_lossy(&res.stderr)
        ));
    }
    if !res.stderr.is_empty() {
        let _ = std::fs::remove_file(&tmp);
        return Err(format!(
            "clang warnings building {}:\n{}",
            out.display(),
            String::from_utf8_lossy(&res.stderr)
        ));
    }
    std::fs::rename(&tmp, out).map_err(|e| format!("cannot rename to {}: {e}", out.display()))
}

fn os(s: &str) -> &std::ffi::OsStr {
    std::ffi::OsStr::new(s)
}

/// `Ok` if `clang -m32` can link a trivial program (checked once).
pub fn native_available() -> Result<(), String> {
    static R: OnceLock<Result<(), String>> = OnceLock::new();
    R.get_or_init(|| {
        let src = b"int main(void) { return 0; }\n";
        let d = dir_for(&[b"probe", src])?;
        let c = d.join("probe.c");
        if !c.exists() {
            write_atomic(&c, src)?;
        }
        clang(&d.join("probe"), &[os("-m32"), c.as_os_str()])
            .map_err(|e| format!("clang -m32 cannot link a trivial program: {e}"))
    })
    .clone()
}

/// `Ok` if the native runner can give a case its own `fs:` base
/// ([`crate::CpuState::fs_base`]): `modify_ldt` works here (checked once).
pub fn fs_segment_available() -> Result<(), String> {
    static R: OnceLock<Result<(), String>> = OnceLock::new();
    R.get_or_init(|| {
        native_available()?;
        let bin = native_runner()?;
        let out = Command::new(&bin)
            .arg("--probe-ldt")
            .output()
            .map_err(|e| format!("cannot run {}: {e}", bin.display()))?;
        if out.status.success() {
            Ok(())
        } else {
            Err(format!(
                "the native runner cannot install an LDT segment for fs: ({}): {}",
                out.status,
                String::from_utf8_lossy(&out.stderr).trim()
            ))
        }
    })
    .clone()
}

/// The native runner binary (built once per harness version).
pub(crate) fn native_runner() -> Result<PathBuf, String> {
    let (h, c, s) = (
        harness("difftest.h"),
        harness("native32.c"),
        harness("native32_tramp.S"),
    );
    let flags = NATIVE_FLAGS.join(" ");
    let d = dir_for(&[
        b"native",
        flags.as_bytes(),
        &read(&h)?,
        &read(&c)?,
        &read(&s)?,
    ])?;
    let out = d.join("native32");
    let inc = harness("");
    let mut args: Vec<&std::ffi::OsStr> = NATIVE_FLAGS.iter().map(|f| os(f)).collect();
    args.extend(WARN_FLAGS.iter().map(|f| os(f)));
    args.extend([os("-I"), inc.as_os_str(), c.as_os_str(), s.as_os_str()]);
    clang(&out, &args)?;
    Ok(out)
}

/// The lifted runner for `cases_c` (the generated case functions), built
/// under `root` (default `target/difftest`).
pub(crate) fn lifted_runner(cases_c: &str, root: Option<&Path>) -> Result<PathBuf, String> {
    let (h, m) = (harness("difftest.h"), harness("lifted_main.c"));
    let (gh, stub) = (
        runtime("include/uc2rt/guest.h"),
        runtime("stub/stub_runtime.c"),
    );
    let flags = GENERATED_C_FLAGS.join(" ");
    let default_root = target_dir().join("difftest");
    let d = dir_in(
        root.unwrap_or(&default_root),
        &[
            b"lifted",
            flags.as_bytes(),
            cases_c.as_bytes(),
            &read(&h)?,
            &read(&m)?,
            &read(&gh)?,
            &read(&stub)?,
        ],
    )?;
    let out = d.join("lifted");
    if out.exists() {
        return Ok(out);
    }
    let c = d.join("cases.c");
    write_atomic(&c, cases_c.as_bytes())?;
    let (inc_rt, inc_h) = (runtime("include"), harness(""));
    let mut args: Vec<&std::ffi::OsStr> = GENERATED_C_FLAGS.iter().map(|f| os(f)).collect();
    args.extend(WARN_FLAGS.iter().map(|f| os(f)));
    args.extend([
        os("-I"),
        inc_rt.as_os_str(),
        os("-I"),
        inc_h.as_os_str(),
        c.as_os_str(),
        m.as_os_str(),
        stub.as_os_str(),
    ]);
    clang(&out, &args)?;
    Ok(out)
}
