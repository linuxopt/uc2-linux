use crate::{components, DirEntry, FsError, GameFs, SourceKind};
use std::os::unix::fs::FileExt;
use std::path::{Path, PathBuf};

pub struct FolderFs {
    root: PathBuf,
}

impl FolderFs {
    pub fn new(root: &Path) -> Self {
        Self { root: root.to_path_buf() }
    }

    /// Resolve a path case-insensitively, component by component.
    fn resolve(&self, path: &str) -> Result<PathBuf, FsError> {
        let mut cur = self.root.clone();
        for comp in components(path) {
            let direct = cur.join(comp);
            if direct.exists() {
                cur = direct;
                continue;
            }
            let found = std::fs::read_dir(&cur)?
                .filter_map(|e| e.ok())
                .find(|e| e.file_name().to_string_lossy().eq_ignore_ascii_case(comp));
            match found {
                Some(e) => cur = e.path(),
                None => return Err(FsError::NotFound(path.to_string())),
            }
        }
        Ok(cur)
    }
}

impl GameFs for FolderFs {
    fn kind(&self) -> SourceKind {
        SourceKind::Folder
    }

    fn read(&self, path: &str) -> Result<Vec<u8>, FsError> {
        Ok(std::fs::read(self.resolve(path)?)?)
    }

    fn read_at(&self, path: &str, offset: u64, buf: &mut [u8]) -> Result<usize, FsError> {
        let f = std::fs::File::open(self.resolve(path)?)?;
        Ok(f.read_at(buf, offset)?)
    }

    fn list(&self, dir: &str) -> Result<Vec<DirEntry>, FsError> {
        let mut out = Vec::new();
        for e in std::fs::read_dir(self.resolve(dir)?)? {
            let e = e?;
            let md = e.metadata()?;
            out.push(DirEntry {
                name: e.file_name().to_string_lossy().into_owned(),
                is_dir: md.is_dir(),
                size: if md.is_dir() { 0 } else { md.len() },
            });
        }
        Ok(out)
    }

    fn size(&self, path: &str) -> Result<u64, FsError> {
        Ok(std::fs::metadata(self.resolve(path)?)?.len())
    }
}
