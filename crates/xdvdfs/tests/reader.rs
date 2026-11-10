use std::fs::File;
use std::path::PathBuf;
use xdvdfs::testimg::build_xiso;
use xdvdfs::{FsError, SourceKind};

fn write_temp(dir: &tempfile::TempDir, name: &str, data: &[u8]) -> PathBuf {
    let p = dir.path().join(name);
    std::fs::write(&p, data).unwrap();
    p
}

fn write_sparse_redump(dir: &tempfile::TempDir, img: &[u8], offset: u64) -> PathBuf {
    use std::os::unix::fs::FileExt;
    let p = dir.path().join("redump.iso");
    let f = File::create(&p).unwrap();
    f.set_len(offset).unwrap();
    f.write_all_at(img, offset).unwrap();
    p
}

fn sample() -> Vec<u8> {
    build_xiso(&[("default.xbe", &b"XBEH1234"[..]), ("System/Default.ini", &b"[x]\n"[..])])
}

#[test]
fn xiso_reads_nested_file_any_case() {
    let d = tempfile::tempdir().unwrap();
    let p = write_temp(&d, "t.iso", &sample());
    let fs = xdvdfs::open(&p).unwrap();
    assert!(matches!(fs.kind(), SourceKind::XIso));
    assert_eq!(fs.read("\\SYSTEM\\default.INI").unwrap(), b"[x]\n");
    assert_eq!(fs.read("/system/default.ini").unwrap(), b"[x]\n");
    assert_eq!(fs.read("DEFAULT.XBE").unwrap(), b"XBEH1234");
    assert_eq!(fs.size("default.xbe").unwrap(), 8);
    let mut buf = [0u8; 4];
    assert_eq!(fs.read_at("default.xbe", 4, &mut buf).unwrap(), 4);
    assert_eq!(&buf, b"1234");
    assert_eq!(fs.read_at("default.xbe", 6, &mut buf).unwrap(), 2);
    assert_eq!(fs.read_at("default.xbe", 99, &mut buf).unwrap(), 0);
}

#[test]
fn redump_offset_detected() {
    let d = tempfile::tempdir().unwrap();
    let p = write_sparse_redump(&d, &build_xiso(&[("a.txt", &b"hi"[..])]), 0x18300000);
    let fs = xdvdfs::open(&p).unwrap();
    assert!(matches!(fs.kind(), SourceKind::Redump { partition_offset: 0x18300000 }));
    assert_eq!(fs.read("a.txt").unwrap(), b"hi");
}

#[test]
fn folder_source_case_insensitive() {
    let d = tempfile::tempdir().unwrap();
    std::fs::write(d.path().join("DEFAULT.XBE"), b"XBEH").unwrap();
    std::fs::create_dir(d.path().join("System")).unwrap();
    std::fs::write(d.path().join("System/default.ini"), b"[x]").unwrap();
    let fs = xdvdfs::open(d.path()).unwrap();
    assert!(matches!(fs.kind(), SourceKind::Folder));
    assert_eq!(fs.read("default.xbe").unwrap(), b"XBEH");
    assert_eq!(fs.read("\\system\\DEFAULT.INI").unwrap(), b"[x]");
    assert!(matches!(fs.read("nope"), Err(FsError::NotFound(_))));
}

#[test]
fn list_root() {
    let d = tempfile::tempdir().unwrap();
    let p = write_temp(&d, "t.iso", &sample());
    let fs = xdvdfs::open(&p).unwrap();
    let mut l = fs.list("").unwrap();
    l.sort_by(|a, b| a.name.cmp(&b.name));
    assert_eq!(l.len(), 2);
    assert_eq!((l[0].name.as_str(), l[0].is_dir), ("System", true));
    assert_eq!((l[1].name.as_str(), l[1].is_dir, l[1].size), ("default.xbe", false, 8));
}

#[test]
fn missing_file_is_not_found() {
    let d = tempfile::tempdir().unwrap();
    let fs = xdvdfs::open(&write_temp(&d, "t.iso", &sample())).unwrap();
    assert!(matches!(fs.read("nope.bin"), Err(FsError::NotFound(_))));
    assert!(matches!(fs.read("System\\nope.bin"), Err(FsError::NotFound(_))));
}

#[test]
fn random_file_is_not_xbox() {
    let d = tempfile::tempdir().unwrap();
    assert!(matches!(xdvdfs::open(&write_temp(&d, "r.iso", &[0x55; 70000])), Err(FsError::NotXbox)));
}

const ROOT_DIR: usize = 33 * 2048;
const DESC: usize = 32 * 2048;

fn open_bytes(img: &[u8]) -> Result<Box<dyn xdvdfs::GameFs>, FsError> {
    let d = tempfile::tempdir().unwrap();
    let p = write_temp(&d, "c.iso", img);
    xdvdfs::open(&p)
}

fn expect_corrupt(img: &[u8]) {
    let fs = open_bytes(img).expect("open should succeed on a valid descriptor");
    assert!(matches!(fs.read("default.xbe"), Err(FsError::Corrupt(_))));
}

#[test]
fn folder_without_default_xbe_is_not_xbox() {
    let d = tempfile::tempdir().unwrap();
    assert!(matches!(xdvdfs::open(d.path()), Err(FsError::NotXbox)));
    std::fs::write(d.path().join("DEFAULT.XBE"), b"x").unwrap();
    assert!(xdvdfs::open(d.path()).is_ok());
}

#[test]
fn truncated_mid_directory_is_corrupt() {
    let mut img = sample();
    img.truncate(0x10800); // root directory starts exactly at EOF
    expect_corrupt(&img);
    let mut img = sample();
    img.truncate(ROOT_DIR + 100);
    expect_corrupt(&img);
}

#[test]
fn truncated_mid_file_is_corrupt() {
    let mut img = sample();
    img.truncate(34 * 2048 + 4); // default.xbe (8 bytes) cut in half
    expect_corrupt(&img);
}

#[test]
fn directory_tree_loop_is_corrupt() {
    let mut img = sample();
    // second entry (at byte 28) points its right child at itself
    img[ROOT_DIR + 28 + 2..ROOT_DIR + 28 + 4].copy_from_slice(&7u16.to_le_bytes());
    expect_corrupt(&img);
}

#[test]
fn entry_offset_out_of_bounds_is_corrupt() {
    let mut img = sample();
    img[ROOT_DIR + 2..ROOT_DIR + 4].copy_from_slice(&0x7000u16.to_le_bytes());
    expect_corrupt(&img);
    let mut img = sample();
    img[DESC + 24..DESC + 28].copy_from_slice(&32u32.to_le_bytes()); // entry header cut off
    expect_corrupt(&img);
}

#[test]
fn entry_name_out_of_bounds_is_corrupt() {
    let mut img = sample();
    img[DESC + 24..DESC + 28].copy_from_slice(&44u32.to_le_bytes()); // second name cut off
    expect_corrupt(&img);
}

#[test]
fn directory_beyond_image_is_corrupt() {
    let mut img = sample();
    img[DESC + 20..DESC + 24].copy_from_slice(&0x00FF_FFFFu32.to_le_bytes());
    expect_corrupt(&img);
}

#[test]
fn oversized_root_size_is_corrupt_without_allocating() {
    let mut img = sample();
    img[DESC + 24..DESC + 28].copy_from_slice(&u32::MAX.to_le_bytes());
    expect_corrupt(&img);
}
