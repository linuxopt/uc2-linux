//! Gated on `UC2_ISO`: the M1 exit criterion. Runs `xrecomp lift --check-ret`
//! on the real disc into `<target>/uc2-gen` (git-ignored, never committed)
//! and `scripts/compile-check.sh` on the output: the lift must be complete
//! (exit 0, no unimplemented instruction, no bad decode, every
//! whole-program check hit allowlisted in the profile and no stale allow
//! entry) and the whole game must compile warning-free and link with
//! `--no-undefined`. Run with `--release`.

use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::Instant;

#[test]
fn real_full_lift() {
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
        eprintln!("UC2_ISO not set; skipping real full lift test");
        return;
    };
    let exe = Path::new(env!("CARGO_BIN_EXE_xrecomp"));
    // <target>/<profile>/xrecomp
    let target: PathBuf = exe.parent().and_then(Path::parent).unwrap().into();
    let out = target.join("uc2-gen");

    let t = Instant::now();
    let lift = Command::new(exe)
        .arg("lift")
        .arg(&iso)
        .arg("-o")
        .arg(&out)
        .arg("--check-ret")
        .output()
        .unwrap();
    let lift_time = t.elapsed();
    let stdout = String::from_utf8_lossy(&lift.stdout);
    eprint!("lift: {stdout}");
    eprintln!("lift time: {lift_time:?}");
    assert_eq!(
        lift.status.code(),
        Some(0),
        "lift failed: {stdout}{}",
        String::from_utf8_lossy(&lift.stderr)
    );

    let report: serde_json::Value =
        serde_json::from_slice(&std::fs::read(out.join("report.json")).unwrap()).unwrap();
    eprintln!(
        "report: functions={} blocks={} instructions={} shards={} rejected_seeds={}",
        report["functions"],
        report["blocks"],
        report["instructions"],
        report["shards"],
        report["rejected_seeds"]
    );
    assert_eq!(report["unimpl"], serde_json::json!({}), "unimpl");
    assert_eq!(report["bad_decodes"], serde_json::json!([]), "bad_decodes");

    // Whole-program checks (R57): every hit allowlisted, no stale allow.
    let hex = |v: &serde_json::Value| -> Vec<String> {
        v.as_array()
            .unwrap()
            .iter()
            .map(|a| format!("{:#x}", a.as_u64().unwrap()))
            .collect()
    };
    let checks = report["checks"].as_object().expect("report checks");
    assert_eq!(checks.len(), xrecomp::checks::CHECKS.len());
    let mut unallowed = Vec::new();
    for (name, c) in checks {
        eprintln!("check {name}: hits={:?}", hex(&c["hits"]));
        for a in hex(&c["unallowed"]) {
            unallowed.push(format!("{name} {a}"));
        }
    }
    assert!(
        unallowed.is_empty(),
        "check hits not allowlisted in the profile: {unallowed:?}"
    );
    assert_eq!(
        report["stale_allows"],
        serde_json::json!([]),
        "profile allow entries that no longer hit"
    );

    let script = Path::new(env!("CARGO_MANIFEST_DIR")).join("../../scripts/compile-check.sh");
    let cc = Command::new("bash")
        .arg(&script)
        .arg(&out)
        .output()
        .unwrap();
    eprint!("compile-check: {}", String::from_utf8_lossy(&cc.stdout));
    assert!(
        cc.status.success(),
        "compile-check failed ({}):\n{}",
        cc.status,
        String::from_utf8_lossy(&cc.stderr)
    );
}
