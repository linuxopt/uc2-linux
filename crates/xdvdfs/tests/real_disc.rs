use sha1::{Digest, Sha1};
use std::path::Path;
use xdvdfs::SourceKind;

fn sha1_hex(b: &[u8]) -> String {
    Sha1::digest(b).iter().map(|x| format!("{x:02x}")).collect()
}

#[test]
fn real_disc() {
    // UC2_ISO: a relative path is resolved against the repository root (R13),
    // not the test's working directory (the crate directory).
    let Some(iso) = std::env::var_os("UC2_ISO").map(|p| {
        let p = std::path::PathBuf::from(p);
        match p.is_relative() {
            true => std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../..").join(p),
            false => p,
        }
    }) else {
        eprintln!("UC2_ISO not set; skipping real disc test");
        return;
    };
    let fs = xdvdfs::open(Path::new(&iso)).unwrap();
    assert!(matches!(fs.kind(), SourceKind::Redump { partition_offset: 0x18300000 }));
    assert_eq!(sha1_hex(&fs.read("default.xbe").unwrap()), "1f6e3417b6a912b5d3503593fd54d9b7a92c4bd0");
    let root: Vec<String> = fs.list("").unwrap().into_iter().map(|e| e.name).collect();
    for n in ["System", "XboxMaps", "default.xbe", "Movies"] {
        assert!(root.contains(&n.to_string()), "missing {n}");
    }
    assert!(fs.read("System\\Default.ini").unwrap().windows(15).any(|w| w == b"FovAngleDegrees"));
}
