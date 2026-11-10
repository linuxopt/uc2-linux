//! Gated on `UC2_ISO`: the M1 exit criterion. Runs `xrecomp lift --check-ret`
//! on the real disc into `<target>/uc2-gen` (git-ignored, never committed)
//! and `scripts/compile-check.sh` on the output: the lift must be complete
//! (exit 0, no unimplemented instruction, no bad decode) and the whole game
//! must compile warning-free and link with `--no-undefined`. Run with
//! `--release`.

use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::Instant;

#[test]
fn real_full_lift() {
    let Ok(iso) = std::env::var("UC2_ISO") else {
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
