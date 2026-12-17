use std::path::Path;
use std::time::Instant;
use xrecomp::discover::{Terminator, discover_excluding};
use xrecomp::image::XbeImage;
use xrecomp::profile::{Profile, profiles_dir};

#[test]
fn real_discover() {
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
        eprintln!("UC2_ISO not set; skipping real discover test");
        return;
    };
    let fs = xdvdfs::open(Path::new(&iso)).unwrap();
    let x = xbe::Xbe::parse(fs.read("default.xbe").unwrap()).unwrap();
    let profile = Profile::load_for("1f6e3417b6a912b5d3503593fd54d9b7a92c4bd0", &profiles_dir())
        .unwrap()
        .unwrap();
    let img = XbeImage::new(&x, &profile);
    let t = Instant::now();
    let p = discover_excluding(
        &img,
        &profile.extra_entries,
        &[],
        &profile.exclude_functions,
    );
    let elapsed = t.elapsed();
    let blocks: usize = p.functions.values().map(|f| f.blocks.len()).sum();
    let insts: usize = p
        .functions
        .values()
        .flat_map(|f| f.blocks.values())
        .map(|b| b.insts.len())
        .sum();
    let switches = p
        .functions
        .values()
        .flat_map(|f| f.blocks.values())
        .filter(|b| matches!(b.term, Terminator::Switch { .. }))
        .count();
    eprintln!(
        "functions={} blocks={blocks} instructions={insts} rejected_seeds={} bad_decodes={} switches={switches} time={elapsed:?}",
        p.functions.len(),
        p.rejected_seeds,
        p.bad_decodes.len()
    );
    assert!(p.functions.len() > 10_000);
    assert!(p.functions.contains_key(&0x26867f));
    // R55: data constants that used to split real code at a fall-through.
    for split in [0x41950, 0x41e94, 0x461a0, 0x80394] {
        assert!(
            !p.functions.contains_key(&split),
            "{split:#x} still splits its function"
        );
    }
    // R65: entries the game calls indirectly, named only by lone code
    // pointers: 0x2b4db3 by one in .data, the other two by pointers
    // embedded in the XPP code section.
    for lone in [0x2b4db3, 0x395735, 0x3957d8] {
        assert!(p.functions.contains_key(&lone), "{lone:#x} not discovered");
    }
    assert!(
        p.bad_decodes.is_empty(),
        "bad decodes: {:x?}",
        p.bad_decodes
    );
}
