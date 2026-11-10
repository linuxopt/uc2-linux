//! Build minimal valid retail XBEs for tests.

use crate::XbeKind;

const BASE: u32 = 0x10000;
const CERT_OFF: usize = 0x200;
const SECT_OFF: usize = 0x400;
const PAGE: usize = 0x1000;

fn put(b: &mut [u8], off: usize, v: u32) {
    b[off..off + 4].copy_from_slice(&v.to_le_bytes());
}

/// Sections are `(name, va, raw data, flags)`; each section's virtual size is
/// its data length rounded up to 0x1000, so the tail reads as zero fill.
pub fn build_xbe(sections: &[(&str, u32, &[u8], u32)], entry: u32) -> Vec<u8> {
    build_xbe_with_imports(sections, entry, &[], XbeKind::Retail)
}

/// As [`build_xbe`], with a kernel thunk table of the given ordinals (in the header region).
pub fn build_xbe_with_imports(
    sections: &[(&str, u32, &[u8], u32)],
    entry: u32,
    imports: &[u32],
    kind: XbeKind,
) -> Vec<u8> {
    let (entry_key, thunk_key) = match kind {
        XbeKind::Retail => (0xA8FC_57AB, 0x5B6D_40B6),
        XbeKind::Debug => (0x9485_9D4B, 0xEFB1_F152),
    };
    let n = sections.len();
    let names_off = SECT_OFF + n * 56;
    let mut name_offs = Vec::new();
    let mut cur = names_off;
    for s in sections {
        name_offs.push(cur);
        cur += s.0.len() + 1;
    }
    let thunk_off = (cur + 3) & !3;
    let end = thunk_off + (imports.len() + 1) * 4;
    let headers_size = end.div_ceil(PAGE) * PAGE;

    let mut out = vec![0u8; headers_size];
    out[..4].copy_from_slice(b"XBEH");
    put(&mut out, 0x104, BASE);
    put(&mut out, 0x108, headers_size as u32);
    put(&mut out, 0x10C, headers_size as u32);
    put(&mut out, 0x118, BASE + CERT_OFF as u32);
    put(&mut out, 0x11C, n as u32);
    put(&mut out, 0x120, BASE + SECT_OFF as u32);
    put(&mut out, 0x128, entry ^ entry_key);
    put(&mut out, 0x158, (BASE + thunk_off as u32) ^ thunk_key);
    put(&mut out, 0x160, 0);
    put(&mut out, 0x164, BASE + SECT_OFF as u32);

    put(&mut out, CERT_OFF, 0x1D0);
    put(&mut out, CERT_OFF + 8, 0x4D57_0021);
    for (i, u) in "Test Title".encode_utf16().enumerate() {
        out[CERT_OFF + 0x0C + i * 2..CERT_OFF + 0x0E + i * 2].copy_from_slice(&u.to_le_bytes());
    }
    put(&mut out, CERT_OFF + 0xA0, 7);

    for (i, &o) in imports.iter().enumerate() {
        put(&mut out, thunk_off + i * 4, 0x8000_0000 | o);
    }

    for (i, (name, va, data, flags)) in sections.iter().enumerate() {
        let h = SECT_OFF + i * 56;
        let raw_off = out.len();
        out.extend_from_slice(data);
        out.resize(out.len().div_ceil(PAGE) * PAGE, 0);
        put(&mut out, h, *flags);
        put(&mut out, h + 4, *va);
        put(&mut out, h + 8, (data.len().div_ceil(PAGE) * PAGE) as u32);
        put(&mut out, h + 12, raw_off as u32);
        put(&mut out, h + 16, data.len() as u32);
        put(&mut out, h + 20, BASE + name_offs[i] as u32);
        out[name_offs[i]..name_offs[i] + name.len()].copy_from_slice(name.as_bytes());
    }
    out
}
