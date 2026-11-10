use crate::{components, DirEntry, FsError, GameFs, SourceKind};
use std::collections::HashSet;
use std::fs::File;
use std::os::unix::fs::FileExt;
use std::path::Path;

const SECTOR: u64 = 2048;
const MAGIC: &[u8; 20] = b"MICROSOFT*XBOX*MEDIA";
const VOLUME_DESC: u64 = 0x10000;
const REDUMP_OFFSETS: [u64; 3] = [0x1830_0000, 0x0FD9_0000, 0x0208_0000];
const ATTR_DIR: u8 = 0x10;

pub struct IsoFs {
    file: File,
    len: u64,
    base: u64,
    kind: SourceKind,
    root_sector: u32,
    root_size: u32,
}

struct Entry {
    name: String,
    sector: u32,
    size: u32,
    is_dir: bool,
}

fn le32(b: &[u8]) -> u32 {
    u32::from_le_bytes([b[0], b[1], b[2], b[3]])
}

impl IsoFs {
    pub fn open(path: &Path) -> Result<Self, FsError> {
        let file = File::open(path)?;
        let len = file.metadata()?.len();
        let mut candidates = vec![(0u64, SourceKind::XIso)];
        candidates.extend(
            REDUMP_OFFSETS.iter().map(|&o| (o, SourceKind::Redump { partition_offset: o })),
        );
        for (base, kind) in candidates {
            let mut d = [0u8; 0x800];
            let n = file.read_at(&mut d, base + VOLUME_DESC)?;
            if n < d.len() || &d[..20] != MAGIC || &d[0x7EC..0x7EC + 20] != MAGIC {
                continue;
            }
            return Ok(Self {
                file,
                len,
                base,
                kind,
                root_sector: le32(&d[20..24]),
                root_size: le32(&d[24..28]),
            });
        }
        Err(FsError::NotXbox)
    }

    fn read_exact_at(&self, off: u64, buf: &mut [u8]) -> Result<(), FsError> {
        let end = off.checked_add(buf.len() as u64).ok_or_else(|| FsError::Corrupt("offset overflow".into()))?;
        if end > self.len {
            return Err(FsError::Corrupt("data extends past the end of the image".into()));
        }
        self.file.read_exact_at(buf, off)?;
        Ok(())
    }

    fn sector_off(&self, sector: u32) -> u64 {
        self.base + sector as u64 * SECTOR
    }

    /// Walk a directory's binary tree and return all entries.
    fn read_dir(&self, sector: u32, size: u32) -> Result<Vec<Entry>, FsError> {
        if size == 0 {
            return Ok(Vec::new());
        }
        let start = self.sector_off(sector);
        if start.saturating_add(size as u64) > self.len {
            return Err(FsError::Corrupt("directory lies beyond the end of the image".into()));
        }
        let mut data = vec![0u8; size as usize];
        self.read_exact_at(start, &mut data)?;
        let mut out = Vec::new();
        let mut seen = HashSet::new();
        let mut stack = vec![0usize];
        while let Some(units) = stack.pop() {
            let off = units * 4;
            if !seen.insert(off) {
                return Err(FsError::Corrupt("directory tree contains a loop".into()));
            }
            if off + 14 > data.len() {
                return Err(FsError::Corrupt("directory entry out of bounds".into()));
            }
            let h = &data[off..];
            let left = u16::from_le_bytes([h[0], h[1]]);
            let right = u16::from_le_bytes([h[2], h[3]]);
            if left == 0xFFFF && right == 0xFFFF {
                continue; // padding / empty directory
            }
            let name_len = h[13] as usize;
            if off + 14 + name_len > data.len() {
                return Err(FsError::Corrupt("directory entry name out of bounds".into()));
            }
            out.push(Entry {
                name: String::from_utf8_lossy(&h[14..14 + name_len]).into_owned(),
                sector: le32(&h[4..8]),
                size: le32(&h[8..12]),
                is_dir: h[12] & ATTR_DIR != 0,
            });
            for child in [right, left] {
                if child != 0 && child != 0xFFFF {
                    stack.push(child as usize);
                }
            }
        }
        Ok(out)
    }

    fn find(&self, path: &str) -> Result<Entry, FsError> {
        let comps = components(path);
        let mut cur = Entry { name: String::new(), sector: self.root_sector, size: self.root_size, is_dir: true };
        for comp in comps {
            if !cur.is_dir {
                return Err(FsError::NotFound(path.to_string()));
            }
            cur = self
                .read_dir(cur.sector, cur.size)?
                .into_iter()
                .find(|e| e.name.eq_ignore_ascii_case(comp))
                .ok_or_else(|| FsError::NotFound(path.to_string()))?;
        }
        Ok(cur)
    }

    fn find_file(&self, path: &str) -> Result<Entry, FsError> {
        let e = self.find(path)?;
        if e.is_dir {
            return Err(FsError::NotFound(path.to_string()));
        }
        Ok(e)
    }
}

impl GameFs for IsoFs {
    fn kind(&self) -> SourceKind {
        self.kind
    }

    fn read(&self, path: &str) -> Result<Vec<u8>, FsError> {
        let e = self.find_file(path)?;
        let off = self.sector_off(e.sector);
        if off.saturating_add(e.size as u64) > self.len {
            return Err(FsError::Corrupt(format!("'{path}' extends past the end of the image")));
        }
        let mut buf = vec![0u8; e.size as usize];
        self.read_exact_at(off, &mut buf)?;
        Ok(buf)
    }

    fn read_at(&self, path: &str, offset: u64, buf: &mut [u8]) -> Result<usize, FsError> {
        let e = self.find_file(path)?;
        if offset >= e.size as u64 {
            return Ok(0);
        }
        let n = buf.len().min((e.size as u64 - offset) as usize);
        self.read_exact_at(self.sector_off(e.sector) + offset, &mut buf[..n])?;
        Ok(n)
    }

    fn list(&self, dir: &str) -> Result<Vec<DirEntry>, FsError> {
        let e = self.find(dir)?;
        if !e.is_dir {
            return Err(FsError::NotFound(dir.to_string()));
        }
        Ok(self
            .read_dir(e.sector, e.size)?
            .into_iter()
            .map(|e| DirEntry { name: e.name, is_dir: e.is_dir, size: if e.is_dir { 0 } else { e.size as u64 } })
            .collect())
    }

    fn size(&self, path: &str) -> Result<u64, FsError> {
        let e = self.find(path)?;
        Ok(if e.is_dir { 0 } else { e.size as u64 })
    }
}
