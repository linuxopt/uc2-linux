use sha1::{Digest, Sha1};
use std::path::Path;
use std::process::{Command, Output};

fn sha1_hex(b: &[u8]) -> String {
    Sha1::digest(b).iter().map(|x| format!("{x:02x}")).collect()
}

fn run(path: &Path, profiles: Option<&Path>) -> (i32, serde_json::Value, Output) {
    let mut c = Command::new(env!("CARGO_BIN_EXE_xrecomp"));
    c.arg("identify").arg("--json").arg(path);
    // Point at an empty dir by default so the repo's real profiles don't interfere.
    match profiles {
        Some(p) => c.env("UC2_PROFILES", p),
        None => c.env("UC2_PROFILES", "/nonexistent-uc2-profiles"),
    };
    let out = c.output().unwrap();
    let stdout = String::from_utf8(out.stdout.clone()).unwrap();
    assert!(stdout.ends_with('\n'), "stdout: {stdout:?}");
    assert_eq!(stdout.matches('\n').count(), 1, "stdout: {stdout:?}");
    let v = serde_json::from_str(&stdout).unwrap();
    (out.status.code().unwrap(), v, out)
}

fn test_iso(dir: &Path) -> (std::path::PathBuf, Vec<u8>) {
    let xbe = xbe::testxbe::build_xbe(&[(".text", 0x11000, &[0x90, 0xC3], 0x1000)], 0x11000);
    let img = xdvdfs::testimg::build_xiso(&[("default.xbe", &xbe)]);
    let d = dir.join("my game (USA, Europe) (En,Fr)");
    std::fs::create_dir(&d).unwrap();
    let p = d.join("my game (USA, Europe) (En,Fr).iso");
    std::fs::write(&p, img).unwrap();
    (p, xbe)
}

#[test]
fn identify_unsupported_test_image() {
    let t = tempfile::tempdir().unwrap();
    let (p, xbe) = test_iso(t.path());
    let (code, v, _) = run(&p, None);
    assert_eq!(code, 2);
    assert_eq!(v["ok"], true);
    assert_eq!(v["supported"], false);
    assert_eq!(v["source"], "xiso");
    assert_eq!(v["xbe_sha1"], sha1_hex(&xbe));
}

#[test]
fn identify_garbage_file() {
    let t = tempfile::tempdir().unwrap();
    let mut x = 12345u32;
    let data: Vec<u8> = (0..70_000)
        .map(|_| {
            x = x.wrapping_mul(1664525).wrapping_add(1013904223);
            (x >> 24) as u8
        })
        .collect();
    let p = t.path().join("garbage.bin");
    std::fs::write(&p, data).unwrap();
    let (code, v, _) = run(&p, None);
    assert_eq!(code, 1);
    assert_eq!(v["ok"], false);
    assert!(v["error"].as_str().unwrap().contains("not an Xbox disc"));
}

#[test]
fn identify_folder_without_xbe() {
    let t = tempfile::tempdir().unwrap();
    let (code, v, _) = run(t.path(), None);
    assert_eq!(code, 1);
    assert_eq!(v["ok"], false);
    assert!(v["error"].as_str().unwrap().contains("default.xbe"));
}

#[test]
fn identify_supported_with_temp_profile() {
    let t = tempfile::tempdir().unwrap();
    let (p, xbe) = test_iso(t.path());
    let sha = sha1_hex(&xbe);
    let pd = t.path().join("profiles");
    std::fs::create_dir(&pd).unwrap();
    std::fs::write(
        pd.join(format!("{sha}.toml")),
        format!("name = \"Test Profile\"\nxbe_sha1 = \"{sha}\"\ncode_sections = [\".text\"]\n"),
    )
    .unwrap();
    let (code, v, _) = run(&p, Some(&pd));
    assert_eq!(code, 0);
    assert_eq!(v["supported"], true);
    assert_eq!(v["profile"], "Test Profile");
}

#[test]
fn identify_real_disc() {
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
        eprintln!("skipping identify_real_disc: UC2_ISO not set");
        return;
    };
    // Use the repo's profiles dir (default lookup).
    let out = Command::new(env!("CARGO_BIN_EXE_xrecomp"))
        .arg("identify")
        .arg("--json")
        .arg(&iso)
        .env_remove("UC2_PROFILES")
        .output()
        .unwrap();
    let v: serde_json::Value = serde_json::from_slice(&out.stdout).unwrap();
    assert_eq!(out.status.code(), Some(0), "{v}");
    assert_eq!(v["title"], "Unreal Championship 2");
    assert_eq!(v["title_id"], "4D570021");
    assert_eq!(v["source"], "redump");
    assert_eq!(v["xbe_sha1"], "1f6e3417b6a912b5d3503593fd54d9b7a92c4bd0");
}
