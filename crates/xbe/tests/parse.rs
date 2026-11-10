use xbe::testxbe::{build_xbe, build_xbe_with_imports};
use xbe::{Xbe, XbeError, XbeKind};

fn sample() -> Vec<u8> {
    build_xbe(
        &[
            (".text", 0x11000, &[0x90, 0x91, 0x92, 0x93][..], 0x6),
            (".data", 0x20000, &[1, 2, 3, 4, 5, 6, 7, 8][..], 0x3),
            ("$$XTIMAGE", 0x30000, &[9u8; 16][..], 0x0),
        ],
        0x11000,
    )
}

#[test]
fn round_trips_sections_and_entry() {
    let x = Xbe::parse(sample()).unwrap();
    assert_eq!(x.base, 0x10000);
    assert_eq!(x.entry, 0x11000);
    assert!(matches!(x.kind, XbeKind::Retail));
    assert_eq!(x.sections.len(), 3);
    let t = x.section(".text").unwrap();
    assert_eq!((t.va, t.raw_size, t.flags), (0x11000, 4, 0x6));
    assert!(x.section("nope").is_none());
    assert_eq!(x.section_at(0x20003).unwrap().name, ".data");
    assert!(x.section_at(0x1f000).is_none());
    assert_eq!(x.read_va(0x20000, 8), Some(&[1, 2, 3, 4, 5, 6, 7, 8][..]));
    assert_eq!(x.read_u32(0x20000), Some(0x04030201));
    assert_eq!(x.title_image(), Some(&[9u8; 16][..]));
    assert_eq!(x.cert.title_name, "Test Title");
    assert_eq!(x.cert.title_id, 0x4D570021);
    assert!(x.kernel_imports.is_empty());
}

#[test]
fn read_va_zero_fills_past_raw_data() {
    let x = Xbe::parse(sample()).unwrap();
    let t = x.section(".text").unwrap();
    assert!(t.vsize > t.raw_size);
    assert_eq!(x.read_va(0x11002, 4), Some(&[0x92, 0x93, 0, 0][..]));
    assert_eq!(x.read_va(0xFFFF_FFF0, 0x20), None);
    assert_eq!(x.read_va(u32::MAX, 2), None);
}

#[test]
fn kernel_imports_in_thunk_order() {
    let b = build_xbe_with_imports(
        &[(".text", 0x11000, &[0xC3][..], 6)],
        0x11000,
        &[40, 360, 1],
        XbeKind::Retail,
    );
    let x = Xbe::parse(b).unwrap();
    assert_eq!(x.kernel_imports, vec![40, 360, 1]);
}

#[test]
fn bad_magic() {
    assert!(matches!(Xbe::parse(vec![0; 100]), Err(XbeError::BadMagic)));
    assert!(matches!(Xbe::parse(vec![]), Err(XbeError::BadMagic)));
}

#[test]
fn truncated_file_is_an_error() {
    let b = sample();
    for n in [4usize, 0x100, 0x178, 0x300, 0x500, b.len() - 0x1000] {
        let r = Xbe::parse(b[..n].to_vec());
        assert!(r.is_err(), "len {n} parsed");
    }
}

#[test]
fn section_table_past_eof() {
    let mut b = sample();
    b[0x120..0x124].copy_from_slice(&0x7000_0000u32.to_le_bytes());
    assert!(matches!(Xbe::parse(b.clone()), Err(XbeError::Truncated)));
    b[0x120..0x124].copy_from_slice(&0x10u32.to_le_bytes()); // below base
    assert!(matches!(Xbe::parse(b), Err(XbeError::BadAddress(0x10))));
}

#[test]
fn huge_section_count_does_not_panic() {
    let mut b = sample();
    b[0x11C..0x120].copy_from_slice(&u32::MAX.to_le_bytes());
    assert!(Xbe::parse(b).is_err());
}

#[test]
fn entry_outside_any_section() {
    let b = build_xbe(&[(".text", 0x11000, &[0xC3][..], 6)], 0x500000);
    assert!(matches!(Xbe::parse(b), Err(XbeError::BadAddress(_))));
}

#[test]
fn fuzz_single_byte_corruption_never_panics() {
    let b = sample();
    for i in 0..b.len().min(0x600) {
        for v in [0x00u8, 0xFF, 0x80] {
            let mut c = b.clone();
            c[i] = v;
            let _ = Xbe::parse(c);
        }
    }
}

#[test]
fn debug_keyed_xbe() {
    let b = build_xbe_with_imports(
        &[(".text", 0x11000, &[0xC3][..], 6)],
        0x11000,
        &[7, 99],
        XbeKind::Debug,
    );
    let x = Xbe::parse(b).unwrap();
    assert!(matches!(x.kind, XbeKind::Debug));
    assert_eq!(x.entry, 0x11000);
    assert_eq!(x.kernel_thunk, 0x10440); // header region, 4-aligned after the section name
    assert_eq!(x.kernel_imports, vec![7, 99]);
}

#[test]
fn overlapping_sections_rejected() {
    let b = build_xbe(
        &[
            (".a", 0x11000, &[1u8; 0x1800][..], 6), // vsize 0x2000 -> ends 0x13000
            (".b", 0x12000, &[2u8; 4][..], 6),
        ],
        0x11000,
    );
    assert!(matches!(Xbe::parse(b), Err(XbeError::BadAddress(0x12000))));
}

#[test]
fn adjacent_sections_accepted() {
    let b = build_xbe(
        &[
            (".a", 0x11000, &[1u8; 0x1000][..], 6),
            (".b", 0x12000, &[2u8; 4][..], 6),
        ],
        0x11000,
    );
    let x = Xbe::parse(b).unwrap();
    assert_eq!(x.read_u32(0x11FFC), Some(0x01010101));
    assert_eq!(x.read_u32(0x12000), Some(0x02020202));
}

#[test]
fn many_sections_parse_quickly() {
    const N: usize = 100_000;
    let base = build_xbe(&[(".text", 0x11000, &[0xC3][..], 6)], 0x11000);
    let name_off = 0x400 + N * 56;
    let thunk_off = name_off + 8;
    let headers = (thunk_off + 4).div_ceil(0x1000) * 0x1000;
    let mut b = base[..0x400].to_vec();
    for i in 0..N {
        let mut h = [0u8; 56];
        h[4..8].copy_from_slice(&(0x11000 + 4 * i as u32).to_le_bytes()); // va
        h[8..12].copy_from_slice(&4u32.to_le_bytes()); // vsize
        h[20..24].copy_from_slice(&(0x10000 + name_off as u32).to_le_bytes());
        b.extend_from_slice(&h);
    }
    b.extend_from_slice(b"s\0\0\0\0\0\0\0\0\0\0\0");
    b.resize(headers, 0);
    b[0x11C..0x120].copy_from_slice(&(N as u32).to_le_bytes());
    b[0x108..0x10C].copy_from_slice(&(headers as u32).to_le_bytes());
    b[0x158..0x15C].copy_from_slice(&((0x10000 + thunk_off as u32) ^ 0x5B6D_40B6).to_le_bytes());
    let t = std::time::Instant::now();
    let x = Xbe::parse(b).unwrap();
    assert!(
        t.elapsed() < std::time::Duration::from_secs(2),
        "took {:?}",
        t.elapsed()
    );
    assert_eq!(x.sections.len(), N);
}

/// Patch a little-endian u32 into a built XBE's header region.
fn patch(b: &mut [u8], off: usize, v: u32) {
    b[off..off + 4].copy_from_slice(&v.to_le_bytes());
}

#[test]
fn stack_commit_comes_from_pe_header_field() {
    let mut b = sample();
    patch(&mut b, 0x130, 0x10000);
    let x = Xbe::parse(b).unwrap();
    assert_eq!(x.stack_commit, 0x10000);
}

#[test]
fn tls_directory_is_read_from_the_va() {
    let mut b = sample();
    // Header region is free at 0x300 (certificate ends at 0x2B0).
    let va = 0x10000 + 0x300;
    patch(&mut b, 0x12C, va);
    for (i, v) in [0x20000u32, 0x20008, 0x20100, 0x20200, 0x40].into_iter().enumerate() {
        patch(&mut b, 0x300 + i * 4, v);
    }
    let x = Xbe::parse(b).unwrap();
    assert_eq!(x.tls, va);
    let t = x.tls_directory().unwrap();
    assert_eq!(
        (t.raw_start, t.raw_end, t.index_addr, t.callbacks, t.zero_fill),
        (0x20000, 0x20008, 0x20100, 0x20200, 0x40)
    );
}

#[test]
fn no_tls_directory_gives_none() {
    let x = Xbe::parse(sample()).unwrap();
    assert_eq!(x.tls, 0);
    assert!(x.tls_directory().is_none());
    // An address outside the image is also None, not a panic.
    let mut b = sample();
    patch(&mut b, 0x12C, 0xdead_0000);
    assert!(Xbe::parse(b).unwrap().tls_directory().is_none());
}

#[test]
fn image_exposes_the_flat_image() {
    let x = Xbe::parse(sample()).unwrap();
    let img = x.image();
    assert_eq!(&img[..4], b"XBEH");
    assert_eq!(&img[0x1000..0x1004], &[0x90, 0x91, 0x92, 0x93]);
    assert_eq!(x.read_va(x.base, img.len()), Some(img));
}
