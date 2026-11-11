use std::path::Path;
use xbe::{Xbe, XbeKind};

#[test]
fn real_xbe() {
    // UC2_ISO: a relative path is resolved against the repository root (R13),
    // not the test's working directory (the crate directory).
    let Some(iso) = std::env::var_os("UC2_ISO").map(|p| {
        let p = std::path::PathBuf::from(p);
        match p.is_relative() {
            true => std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../..").join(p),
            false => p,
        }
    }) else {
        eprintln!("UC2_ISO not set; skipping real xbe test");
        return;
    };
    let fs = xdvdfs::open(Path::new(&iso)).unwrap();
    let x = Xbe::parse(fs.read("default.xbe").unwrap()).unwrap();
    assert_eq!(
        (x.base, x.entry, x.kernel_thunk, x.tls),
        (0x10000, 0x26867f, 0x39d460, 0x39dd24)
    );
    assert!(matches!(x.kind, XbeKind::Retail));
    assert_eq!(x.stack_commit, 0x40000);
    let t = x.tls_directory().expect("UC2 has a TLS directory");
    // No template data, 8 bytes of zero fill, the index slot in a section.
    assert_eq!((t.raw_start, t.raw_end, t.callbacks, t.zero_fill), (0, 0, 0, 8));
    assert!(x.section_at(t.index_addr).is_some());
    assert_eq!(x.image().len(), 0x469688);
    assert_eq!(x.sections.len(), 18);
    assert_eq!(
        x.section(".text").map(|s| (s.va, s.vsize, s.raw_off)),
        Some((0x11000, 0x2b422c, 0x1000))
    );
    assert_eq!(
        x.section(".rdata").map(|s| (s.va, s.raw_off)),
        Some((0x39d460, 0x38f000))
    );
    assert_eq!(
        (x.cert.title_id, x.cert.title_name.as_str(), x.cert.region),
        (0x4D570021, "Unreal Championship 2", 7)
    );
    assert_eq!(x.libraries.len(), 13);
    assert!(x.libraries.iter().all(|l| l.build == 5849));
    assert_eq!(x.kernel_imports.len(), 156);
    assert_eq!(*x.kernel_imports.iter().max().unwrap(), 360);
    assert_eq!(x.title_image().map(|b| b.len()), Some(0x2800));
}
