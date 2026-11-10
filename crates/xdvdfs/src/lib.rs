//! Read Xbox game discs: Redump ISO, XISO, or an extracted folder.

mod folder;
mod iso;
#[cfg(any(test, feature = "testimg"))]
pub mod testimg;

use std::path::Path;

/// Where the game files come from.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum SourceKind {
    Redump { partition_offset: u64 },
    XIso,
    Folder,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DirEntry {
    pub name: String,
    pub is_dir: bool,
    pub size: u64,
}

#[derive(Debug, thiserror::Error)]
pub enum FsError {
    #[error("could not read the game data: {0}")]
    Io(#[from] std::io::Error),
    #[error("this does not look like an Xbox disc image or game folder")]
    NotXbox,
    #[error("'{0}' was not found on the disc")]
    NotFound(String),
    #[error("the disc image is damaged or truncated: {0}")]
    Corrupt(String),
}

pub trait GameFs: Send + Sync {
    fn kind(&self) -> SourceKind;
    fn read(&self, path: &str) -> Result<Vec<u8>, FsError>;
    fn read_at(&self, path: &str, offset: u64, buf: &mut [u8]) -> Result<usize, FsError>;
    fn list(&self, dir: &str) -> Result<Vec<DirEntry>, FsError>;
    fn size(&self, path: &str) -> Result<u64, FsError>;
}

/// Split a path on `/` and `\`, dropping empty components.
pub(crate) fn components(path: &str) -> Vec<&str> {
    path.split(['/', '\\']).filter(|c| !c.is_empty()).collect()
}

/// Open a Redump/XISO image file or an extracted game folder.
pub fn open(path: &Path) -> Result<Box<dyn GameFs>, FsError> {
    if path.is_dir() {
        let fs = folder::FolderFs::new(path);
        if fs.read("default.xbe").is_err() {
            return Err(FsError::NotXbox);
        }
        Ok(Box::new(fs))
    } else {
        Ok(Box::new(iso::IsoFs::open(path)?))
    }
}
