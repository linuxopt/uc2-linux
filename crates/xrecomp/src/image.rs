//! The guest memory view that function discovery works on.

use crate::profile::Profile;
use std::ops::Range;
use xbe::Xbe;

pub trait Image {
    /// Bytes at `[va, va+len)`, or `None` if any of them is unmapped.
    fn read(&self, va: u32, len: usize) -> Option<&[u8]>;
    /// Whether `va` lies in a code range.
    fn is_code(&self, va: u32) -> bool;
    /// Ranges scanned for code pointers (vtables and lone pointers).
    fn data_ranges(&self) -> Vec<Range<u32>>;
    /// The code ranges, also scanned for code pointers in bytes that are
    /// not decoded code.
    fn code_ranges(&self) -> Vec<Range<u32>>;
    fn entry(&self) -> u32;
    /// The kernel import thunk table; pointers into it are never code seeds.
    fn kernel_thunk(&self) -> Range<u32>;
}

fn contains(ranges: &[Range<u32>], va: u32) -> bool {
    ranges.iter().any(|r| r.contains(&va))
}

/// An XBE whose code ranges are exactly the profile's `code_sections`
/// (section flags are not trusted: `.rdata` is marked executable).
pub struct XbeImage<'a> {
    xbe: &'a Xbe,
    code: Vec<Range<u32>>,
    data: Vec<Range<u32>>,
}

impl<'a> XbeImage<'a> {
    pub fn new(xbe: &'a Xbe, profile: &Profile) -> XbeImage<'a> {
        let mut code = Vec::new();
        let mut data = Vec::new();
        for s in &xbe.sections {
            let r = s.va..s.va.saturating_add(s.vsize);
            if profile.code_sections.contains(&s.name) {
                code.push(r);
            } else {
                data.push(r);
            }
        }
        XbeImage { xbe, code, data }
    }
}

impl Image for XbeImage<'_> {
    fn read(&self, va: u32, len: usize) -> Option<&[u8]> {
        self.xbe.read_va(va, len)
    }
    fn is_code(&self, va: u32) -> bool {
        contains(&self.code, va)
    }
    fn data_ranges(&self) -> Vec<Range<u32>> {
        self.data.clone()
    }
    fn code_ranges(&self) -> Vec<Range<u32>> {
        self.code.clone()
    }
    fn entry(&self) -> u32 {
        self.xbe.entry
    }
    fn kernel_thunk(&self) -> Range<u32> {
        let n = 4 * (self.xbe.kernel_imports.len() as u32 + 1);
        self.xbe.kernel_thunk..self.xbe.kernel_thunk.saturating_add(n)
    }
}

/// A hand-built image for tests: `code` and `data` chunks at given addresses.
#[derive(Debug, Clone, Default)]
pub struct TestImage {
    pub code: Vec<(u32, Vec<u8>)>,
    pub data: Vec<(u32, Vec<u8>)>,
    pub entry: u32,
}

fn chunk_range(c: &(u32, Vec<u8>)) -> Range<u32> {
    c.0..c.0 + c.1.len() as u32
}

impl Image for TestImage {
    fn read(&self, va: u32, len: usize) -> Option<&[u8]> {
        self.code
            .iter()
            .chain(&self.data)
            .find_map(|(base, bytes)| {
                let off = va.checked_sub(*base)? as usize;
                bytes.get(off..off.checked_add(len)?)
            })
    }
    fn is_code(&self, va: u32) -> bool {
        self.code.iter().any(|c| chunk_range(c).contains(&va))
    }
    fn data_ranges(&self) -> Vec<Range<u32>> {
        self.data.iter().map(chunk_range).collect()
    }
    fn code_ranges(&self) -> Vec<Range<u32>> {
        self.code.iter().map(chunk_range).collect()
    }
    fn entry(&self) -> u32 {
        self.entry
    }
    fn kernel_thunk(&self) -> Range<u32> {
        0..0
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::collections::BTreeMap;

    #[test]
    fn xbe_image_uses_profile_code_sections() {
        let code = [0x90u8, 0xC3];
        let rdata = [0u8; 8];
        let bytes = xbe::testxbe::build_xbe_with_imports(
            &[(".text", 0x11000, &code, 6), (".rdata", 0x12000, &rdata, 6)],
            0x11000,
            &[1, 2, 3],
            xbe::XbeKind::Retail,
        );
        let x = Xbe::parse(bytes).unwrap();
        let p = Profile {
            name: "t".into(),
            xbe_sha1: "00".into(),
            code_sections: vec![".text".into()],
            extra_entries: vec![],
            exclude_functions: vec![],
            allow: vec![],
            functions: BTreeMap::new(),
        };
        let img = XbeImage::new(&x, &p);
        assert!(img.is_code(0x11000) && img.is_code(0x11FFF));
        assert!(
            !img.is_code(0x12000),
            ".rdata is not code despite its flags"
        );
        assert_eq!(img.data_ranges(), vec![0x12000..0x13000]);
        assert_eq!(img.code_ranges(), vec![0x11000..0x12000]);
        assert_eq!(img.entry(), 0x11000);
        assert_eq!(img.kernel_thunk(), x.kernel_thunk..x.kernel_thunk + 16);
        assert_eq!(img.read(0x11000, 2), Some(&code[..]));
        assert_eq!(img.read(0x11002, 2), Some(&[0u8, 0][..]), "zero fill");
    }

    #[test]
    fn test_image_reads_within_chunks() {
        let t = TestImage {
            code: vec![(0x100, vec![1, 2, 3])],
            data: vec![(0x200, vec![4, 5])],
            entry: 0x100,
        };
        assert_eq!(t.read(0x101, 2), Some(&[2u8, 3][..]));
        assert_eq!(t.read(0x102, 2), None);
        assert_eq!(t.read(0x200, 2), Some(&[4u8, 5][..]));
        assert!(t.is_code(0x102) && !t.is_code(0x103) && !t.is_code(0x200));
        assert_eq!(t.data_ranges(), vec![0x200..0x202]);
        assert_eq!(t.code_ranges(), vec![0x100..0x103]);
    }
}
