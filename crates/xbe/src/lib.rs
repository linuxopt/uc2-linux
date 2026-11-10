//! Parser for Xbox executables (`default.xbe`).

#[cfg(any(test, feature = "testxbe"))]
pub mod testxbe;

const RETAIL_ENTRY_KEY: u32 = 0xA8FC_57AB;
const RETAIL_THUNK_KEY: u32 = 0x5B6D_40B6;
const DEBUG_ENTRY_KEY: u32 = 0x9485_9D4B;
const DEBUG_THUNK_KEY: u32 = 0xEFB1_F152;

/// Refuse images whose mapped span exceeds this (guards hostile section sizes).
const MAX_IMAGE: u64 = 256 * 1024 * 1024;
const SECTION_HEADER_SIZE: u64 = 56;
const LIB_HEADER_SIZE: u64 = 16;
const MIN_HEADER: usize = 0x178;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum XbeKind {
    Retail,
    Debug,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, thiserror::Error)]
pub enum XbeError {
    #[error("not an Xbox executable (bad magic)")]
    BadMagic,
    #[error("the executable is truncated or damaged")]
    Truncated,
    #[error("the executable refers to an invalid address {0:#x}")]
    BadAddress(u32),
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Section {
    pub name: String,
    pub flags: u32,
    pub va: u32,
    pub vsize: u32,
    pub raw_off: u32,
    pub raw_size: u32,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Certificate {
    pub title_id: u32,
    pub title_name: String,
    pub region: u32,
    pub version: u32,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct LibVersion {
    pub name: String,
    pub major: u16,
    pub minor: u16,
    pub build: u16,
    pub flags: u16,
}

/// The TLS directory an XBE's header points at (the PE `IMAGE_TLS_DIRECTORY`
/// layout: start/end of the raw template, index address, callback array
/// address, size of zero fill).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct TlsDirectory {
    pub raw_start: u32,
    pub raw_end: u32,
    pub index_addr: u32,
    pub callbacks: u32,
    pub zero_fill: u32,
}

#[derive(Debug, Clone)]
pub struct Xbe {
    pub base: u32,
    pub entry: u32,
    pub kind: XbeKind,
    pub kernel_thunk: u32,
    /// Virtual address of the TLS directory (0 when the image has none).
    pub tls: u32,
    /// Default stack commit size from the XBE header (`dwPeStackCommit`).
    pub stack_commit: u32,
    pub cert: Certificate,
    pub sections: Vec<Section>,
    pub libraries: Vec<LibVersion>,
    /// Kernel ordinals in thunk-table order.
    pub kernel_imports: Vec<u32>,
    /// Flat memory image starting at `base`: header region plus every
    /// section (zero-filled past its raw data).
    image: Vec<u8>,
}

fn u32_at(b: &[u8], off: usize) -> Result<u32, XbeError> {
    let s = b
        .get(off..off.checked_add(4).ok_or(XbeError::Truncated)?)
        .ok_or(XbeError::Truncated)?;
    Ok(u32::from_le_bytes(s.try_into().unwrap()))
}

fn u16_at(b: &[u8], off: usize) -> Result<u16, XbeError> {
    let s = b
        .get(off..off.checked_add(2).ok_or(XbeError::Truncated)?)
        .ok_or(XbeError::Truncated)?;
    Ok(u16::from_le_bytes(s.try_into().unwrap()))
}

/// Slice of the file addressed by a header-region virtual address.
fn hdr(bytes: &[u8], base: u32, va: u32, len: u64) -> Result<&[u8], XbeError> {
    let off = va.checked_sub(base).ok_or(XbeError::BadAddress(va))? as u64;
    let end = off.checked_add(len).ok_or(XbeError::Truncated)?;
    if end > bytes.len() as u64 {
        return Err(XbeError::Truncated);
    }
    Ok(&bytes[off as usize..end as usize])
}

fn c_string(bytes: &[u8], base: u32, va: u32) -> Result<String, XbeError> {
    let off = va.checked_sub(base).ok_or(XbeError::BadAddress(va))? as usize;
    let rest = bytes.get(off..).ok_or(XbeError::Truncated)?;
    let n = rest
        .iter()
        .position(|&c| c == 0)
        .ok_or(XbeError::Truncated)?;
    Ok(String::from_utf8_lossy(&rest[..n]).into_owned())
}

impl Xbe {
    pub fn parse(bytes: Vec<u8>) -> Result<Xbe, XbeError> {
        if bytes.get(..4) != Some(b"XBEH") {
            return Err(XbeError::BadMagic);
        }
        if bytes.len() < MIN_HEADER {
            return Err(XbeError::Truncated);
        }
        let base = u32_at(&bytes, 0x104)?;
        let headers_size = u32_at(&bytes, 0x108)? as usize;
        let cert_addr = u32_at(&bytes, 0x118)?;
        let section_count = u32_at(&bytes, 0x11C)?;
        let section_addr = u32_at(&bytes, 0x120)?;
        let entry_enc = u32_at(&bytes, 0x128)?;
        let tls = u32_at(&bytes, 0x12C)?;
        let stack_commit = u32_at(&bytes, 0x130)?;
        let thunk_enc = u32_at(&bytes, 0x158)?;
        let lib_count = u32_at(&bytes, 0x160)?;
        let lib_addr = u32_at(&bytes, 0x164)?;
        if headers_size > bytes.len() {
            return Err(XbeError::Truncated);
        }

        // Certificate.
        let c = hdr(&bytes, base, cert_addr, 0xB0)?;
        let name_units: Vec<u16> = (0..40)
            .map(|i| u16::from_le_bytes([c[0x0C + i * 2], c[0x0D + i * 2]]))
            .take_while(|&u| u != 0)
            .collect();
        let cert = Certificate {
            title_id: u32_at(c, 8)?,
            title_name: String::from_utf16_lossy(&name_units),
            region: u32_at(c, 0xA0)?,
            version: u32_at(c, 0xAC)?,
        };

        // Sections.
        let table = hdr(
            &bytes,
            base,
            section_addr,
            (section_count as u64) * SECTION_HEADER_SIZE,
        )?;
        let mut sections = Vec::with_capacity(section_count as usize);
        for i in 0..section_count as usize {
            let h = &table[i * 56..i * 56 + 56];
            let raw_off = u32_at(h, 12)?;
            let raw_size = u32_at(h, 16)?;
            if raw_off as u64 + raw_size as u64 > bytes.len() as u64 {
                return Err(XbeError::Truncated);
            }
            let s = Section {
                name: c_string(&bytes, base, u32_at(h, 20)?)?,
                flags: u32_at(h, 0)?,
                va: u32_at(h, 4)?,
                vsize: u32_at(h, 8)?,
                raw_off,
                raw_size,
            };
            if s.va < base {
                return Err(XbeError::BadAddress(s.va));
            }
            sections.push(s);
        }

        // Sections must not overlap (empty ones occupy nothing). Sorted by
        // address, any overlap shows up between neighbours: O(n log n).
        let mut order: Vec<usize> = (0..sections.len())
            .filter(|&i| sections[i].vsize != 0)
            .collect();
        order.sort_by_key(|&i| (sections[i].va, i));
        for w in order.windows(2) {
            let (a, b) = (&sections[w[0]], &sections[w[1]]);
            if (b.va as u64) < a.va as u64 + a.vsize as u64 {
                return Err(XbeError::BadAddress(sections[w[0].max(w[1])].va));
            }
        }

        // Libraries.
        let ltable = hdr(&bytes, base, lib_addr, (lib_count as u64) * LIB_HEADER_SIZE)?;
        let mut libraries = Vec::with_capacity(lib_count as usize);
        for i in 0..lib_count as usize {
            let h = &ltable[i * 16..i * 16 + 16];
            let n = h[..8].iter().position(|&c| c == 0).unwrap_or(8);
            libraries.push(LibVersion {
                name: String::from_utf8_lossy(&h[..n]).into_owned(),
                major: u16_at(h, 8)?,
                minor: u16_at(h, 10)?,
                build: u16_at(h, 12)?,
                flags: u16_at(h, 14)?,
            });
        }

        // Flat image.
        let mut span = headers_size as u64;
        for s in &sections {
            span = span.max((s.va - base) as u64 + s.vsize as u64);
        }
        if span > MAX_IMAGE {
            return Err(XbeError::BadAddress(base.wrapping_add(span as u32)));
        }
        let mut image = vec![0u8; span as usize];
        image[..headers_size].copy_from_slice(&bytes[..headers_size]);
        for s in &sections {
            let n = s.raw_size.min(s.vsize) as usize;
            let dst = (s.va - base) as usize;
            let src = s.raw_off as usize;
            image[dst..dst + n].copy_from_slice(&bytes[src..src + n]);
        }

        let mut x = Xbe {
            base,
            entry: 0,
            kind: XbeKind::Retail,
            kernel_thunk: 0,
            tls,
            stack_commit,
            cert,
            sections,
            libraries,
            kernel_imports: Vec::new(),
            image,
        };

        // Retail first; fall back to debug if the decoded entry is not in a section.
        let (kind, entry, thunk) = if x.section_at(entry_enc ^ RETAIL_ENTRY_KEY).is_some() {
            (
                XbeKind::Retail,
                entry_enc ^ RETAIL_ENTRY_KEY,
                thunk_enc ^ RETAIL_THUNK_KEY,
            )
        } else if x.section_at(entry_enc ^ DEBUG_ENTRY_KEY).is_some() {
            (
                XbeKind::Debug,
                entry_enc ^ DEBUG_ENTRY_KEY,
                thunk_enc ^ DEBUG_THUNK_KEY,
            )
        } else {
            return Err(XbeError::BadAddress(entry_enc ^ RETAIL_ENTRY_KEY));
        };
        x.kind = kind;
        x.entry = entry;
        x.kernel_thunk = thunk;

        let mut va = thunk;
        loop {
            let v = x.read_u32(va).ok_or(XbeError::BadAddress(va))?;
            if v == 0 {
                break;
            }
            x.kernel_imports.push(v & 0x7FFF_FFFF);
            va = va.checked_add(4).ok_or(XbeError::BadAddress(va))?;
        }
        Ok(x)
    }

    /// Bytes at `[va, va+len)` of the loaded image; bytes beyond a section's
    /// raw data read as zero. `None` if the range is outside the image.
    pub fn read_va(&self, va: u32, len: usize) -> Option<&[u8]> {
        let off = va.checked_sub(self.base)? as usize;
        self.image.get(off..off.checked_add(len)?)
    }

    /// The flat memory image starting at `base` (headers, then every
    /// section, zero-filled past its raw data).
    pub fn image(&self) -> &[u8] {
        &self.image
    }

    /// The TLS directory at `tls`; `None` if the image has no TLS directory
    /// or its address is not inside the image.
    pub fn tls_directory(&self) -> Option<TlsDirectory> {
        if self.tls == 0 {
            return None;
        }
        let r = |i: u32| self.read_u32(self.tls.checked_add(i * 4)?);
        Some(TlsDirectory {
            raw_start: r(0)?,
            raw_end: r(1)?,
            index_addr: r(2)?,
            callbacks: r(3)?,
            zero_fill: r(4)?,
        })
    }

    pub fn read_u32(&self, va: u32) -> Option<u32> {
        Some(u32::from_le_bytes(self.read_va(va, 4)?.try_into().ok()?))
    }

    pub fn section_at(&self, va: u32) -> Option<&Section> {
        self.sections
            .iter()
            .find(|s| va >= s.va && (va - s.va) < s.vsize)
    }

    pub fn section(&self, name: &str) -> Option<&Section> {
        self.sections.iter().find(|s| s.name == name)
    }

    /// Raw bytes of the `$$XTIMAGE` section (title image).
    pub fn title_image(&self) -> Option<&[u8]> {
        let s = self.section("$$XTIMAGE")?;
        self.read_va(s.va, s.raw_size as usize)
    }
}
