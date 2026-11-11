//! Gated on `UC2_ISO`: lifts every function of the real XBE in memory and
//! checks that none fails (emission and compilation are Tasks 16/17). Run
//! with `--release`.

use std::path::Path;
use std::time::Instant;
use xrecomp::discover::discover_excluding;
use xrecomp::image::{Image, XbeImage};
use xrecomp::lift::{LiftCtx, flags_live_out, kernel_slots_from_xbe, lift_function};
use xrecomp::liveness::entry_live_ins;
use xrecomp::profile::{Profile, profiles_dir};

#[test]
fn real_lift() {
    // UC2_ISO: a relative path is resolved against the repository root (R13),
    // not the test's working directory (the crate directory).
    let Some(iso) = std::env::var_os("UC2_ISO").map(|p| {
        let p = std::path::PathBuf::from(p);
        match p.is_relative() {
            true => std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
                .join("../..")
                .join(p),
            false => p,
        }
    }) else {
        eprintln!("UC2_ISO not set; skipping real lift test");
        return;
    };
    let fs = xdvdfs::open(Path::new(&iso)).unwrap();
    let x = xbe::Xbe::parse(fs.read("default.xbe").unwrap()).unwrap();
    let profile = Profile::load_for("1f6e3417b6a912b5d3503593fd54d9b7a92c4bd0", &profiles_dir())
        .unwrap()
        .unwrap();
    let img = XbeImage::new(&x, &profile);
    let p = discover_excluding(
        &img,
        &profile.extra_entries,
        &[],
        &profile.exclude_functions,
    );
    let entry_live = entry_live_ins(&p, &|s| flags_live_out(Some(&profile), s));
    let cx = LiftCtx {
        entry_live: Some(&entry_live),
        kernel_thunk: img.kernel_thunk(),
        kernel_slots: kernel_slots_from_xbe(&x),
        profile: Some(&profile),
        check_ret: true,
        ..LiftCtx::default()
    };
    let t = Instant::now();
    let mut errors = Vec::new();
    let mut bytes = 0usize;
    for f in p.functions.values() {
        match lift_function(&p, f, &cx) {
            Ok(c) => bytes += c.len(),
            Err(e) => errors.push((f.start, e)),
        }
    }
    let elapsed = t.elapsed();
    let mut hist: Vec<(String, u64)> = cx.unimpl.borrow().clone().into_iter().collect();
    hist.sort_by(|a, b| b.1.cmp(&a.1).then_with(|| a.0.cmp(&b.0)));
    let total: u64 = hist.iter().map(|h| h.1).sum();
    eprintln!(
        "functions={} lifted={} lift_errors={} c_bytes={bytes} unimpl_total={total} unimpl_kinds={} time={elapsed:?}",
        p.functions.len(),
        p.functions.len() - errors.len(),
        errors.len(),
        hist.len()
    );
    for (what, n) in &hist {
        eprintln!("  {n:>8}  {what}");
    }
    assert!(
        errors.is_empty(),
        "lift errors: {:x?}",
        &errors[..errors.len().min(20)]
    );
}
