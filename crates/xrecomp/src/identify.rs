use crate::profile::{Profile, profiles_dir};
use serde::Serialize;
use sha1::{Digest, Sha1};
use std::path::Path;
use xdvdfs::{FsError, SourceKind};

#[derive(Debug, Default, Serialize)]
pub struct Identity {
    pub ok: bool,
    pub error: Option<String>,
    pub source: Option<String>,
    pub xbe_sha1: Option<String>,
    pub title: Option<String>,
    pub title_id: Option<String>,
    pub supported: bool,
    pub profile: Option<String>,
}

fn fail(msg: String) -> Identity {
    Identity {
        error: Some(msg),
        ..Default::default()
    }
}

pub fn identify(path: &Path) -> Identity {
    let fs = match xdvdfs::open(path) {
        Ok(fs) => fs,
        Err(FsError::NotXbox) if path.is_dir() => {
            return fail(format!(
                "folder '{}' does not contain a default.xbe",
                path.display()
            ));
        }
        Err(FsError::NotXbox) => {
            return fail(format!("'{}' is not an Xbox disc image", path.display()));
        }
        Err(e) => return fail(e.to_string()),
    };
    let source = match fs.kind() {
        SourceKind::Redump { .. } => "redump",
        SourceKind::XIso => "xiso",
        SourceKind::Folder => "folder",
    };
    let bytes = match fs.read("default.xbe") {
        Ok(b) => b,
        Err(e) => return fail(format!("cannot read default.xbe: {e}")),
    };
    let sha1: String = Sha1::digest(&bytes)
        .iter()
        .map(|b| format!("{b:02x}"))
        .collect();
    let x = match xbe::Xbe::parse(bytes) {
        Ok(x) => x,
        Err(e) => return fail(format!("default.xbe is not a valid XBE: {e}")),
    };
    let (profile, error) = match Profile::load_for(&sha1, &profiles_dir()) {
        Ok(p) => (p, None),
        Err(e) => {
            eprintln!("warning: {e}");
            (None, None::<String>)
        }
    };
    Identity {
        ok: true,
        error,
        source: Some(source.into()),
        xbe_sha1: Some(sha1),
        title: Some(x.cert.title_name.clone()),
        title_id: Some(format!("{:08X}", x.cert.title_id)),
        supported: profile.is_some(),
        profile: profile.map(|p| p.name),
    }
}
