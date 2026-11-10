//! Builder for small synthetic XISO images, for tests.

use std::collections::BTreeMap;

const SECTOR: usize = 2048;

#[derive(Default)]
struct Node {
    files: BTreeMap<String, Vec<u8>>,
    dirs: BTreeMap<String, Node>,
}

fn upper(s: &str) -> String {
    s.to_ascii_uppercase()
}

fn sectors(n: usize) -> usize {
    n.div_ceil(SECTOR)
}

/// Serialize one directory as a right-leaning chain sorted by uppercase name.
fn dir_bytes(items: &[(String, u32, u32, bool)]) -> Vec<u8> {
    let mut sorted: Vec<_> = items.iter().collect();
    sorted.sort_by_key(|i| upper(&i.0));
    let mut offs = Vec::new();
    let mut pos = 0usize;
    for i in &sorted {
        offs.push(pos);
        pos += (14 + i.0.len()).next_multiple_of(4);
    }
    let mut out = vec![0u8; pos];
    for (k, (name, sector, size, is_dir)) in sorted.iter().map(|i| (&i.0, i.1, i.2, i.3)).enumerate() {
        let o = offs[k];
        let right = if k + 1 < offs.len() { (offs[k + 1] / 4) as u16 } else { 0 };
        out[o + 2..o + 4].copy_from_slice(&right.to_le_bytes());
        out[o + 4..o + 8].copy_from_slice(&sector.to_le_bytes());
        out[o + 8..o + 12].copy_from_slice(&size.to_le_bytes());
        out[o + 12] = if is_dir { 0x10 } else { 0x20 };
        out[o + 13] = name.len() as u8;
        out[o + 14..o + 14 + name.len()].copy_from_slice(name.as_bytes());
    }
    let padded = sectors(out.len().max(1)) * SECTOR;
    out.resize(padded, 0xFF);
    out
}

/// Lay out `node` at the next free sector; returns (sector, size).
fn layout(node: &Node, next: &mut u32, image: &mut Vec<(u32, Vec<u8>)>) -> (u32, u32) {
    // Reserve this directory's sectors first, so its position is known to the parent.
    let dir_sector = *next;
    let mut items = Vec::new();
    // Size of the directory depends only on names, so compute it up front.
    let mut name_bytes = 0usize;
    for n in node.files.keys().chain(node.dirs.keys()) {
        name_bytes += (14 + n.len()).next_multiple_of(4);
    }
    *next += sectors(name_bytes.max(1)) as u32;
    for (name, data) in &node.files {
        let s = *next;
        *next += sectors(data.len()) as u32;
        image.push((s, data.clone()));
        items.push((name.clone(), s, data.len() as u32, false));
    }
    for (name, sub) in &node.dirs {
        let (s, sz) = layout(sub, next, image);
        items.push((name.clone(), s, sz, true));
    }
    let bytes = dir_bytes(&items);
    let size = bytes.len() as u32;
    image.push((dir_sector, bytes));
    (dir_sector, size)
}

/// Build a valid XISO image from `(path, contents)` pairs. Paths use `/`.
pub fn build_xiso(files: &[(&str, &[u8])]) -> Vec<u8> {
    let mut root = Node::default();
    for (path, data) in files {
        let comps: Vec<&str> = path.split('/').filter(|c| !c.is_empty()).collect();
        let (name, dirs) = comps.split_last().expect("empty path");
        let mut n = &mut root;
        for d in dirs {
            n = n.dirs.entry((*d).to_string()).or_default();
        }
        n.files.insert((*name).to_string(), data.to_vec());
    }
    let mut next = 33u32;
    let mut parts = Vec::new();
    let (root_sector, root_size) = layout(&root, &mut next, &mut parts);

    let mut img = vec![0u8; next as usize * SECTOR];
    let magic = b"MICROSOFT*XBOX*MEDIA";
    let d = 32 * SECTOR;
    img[d..d + 20].copy_from_slice(magic);
    img[d + 20..d + 24].copy_from_slice(&root_sector.to_le_bytes());
    img[d + 24..d + 28].copy_from_slice(&root_size.to_le_bytes());
    img[d + 0x7EC..d + 0x7EC + 20].copy_from_slice(magic);
    for (sector, bytes) in parts {
        let o = sector as usize * SECTOR;
        img[o..o + bytes.len()].copy_from_slice(&bytes);
    }
    img
}
