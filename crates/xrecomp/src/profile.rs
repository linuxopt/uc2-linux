use serde::Deserialize;
use std::collections::BTreeMap;
use std::path::{Path, PathBuf};

#[derive(Debug, Clone, PartialEq)]
pub struct FuncInfo {
    pub name: String,
    pub flags_live_out: bool,
    /// Replaced by the runtime handler of this name (`uc2_hle`): the
    /// function's body becomes a call to it.
    pub hle: Option<String>,
    /// Log every entry (with its register and stack arguments) through the
    /// runtime's `@trace` handler, then run the function as usual.
    pub trace: bool,
    /// Calls the runtime handler of this name on entry (it observes or
    /// adjusts state and returns), then runs the function as usual.
    pub hook: Option<String>,
    /// Calls the runtime handler of this name after the function returns
    /// (ESP past the return address): it can adjust what the function left.
    pub hook_exit: Option<String>,
}

/// A known benign hit of a whole-program check ([`crate::checks`]).
///
/// TOML: `[[allow]]` tables with `check` (a [`crate::checks::CHECKS`] name),
/// `addr` (an integer, e.g. `0x31627a`) and a non-empty `reason`.
#[derive(Debug, Clone, PartialEq, Eq, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Allow {
    pub check: String,
    pub addr: u32,
    pub reason: String,
}

#[derive(Debug, Clone, PartialEq)]
pub struct Profile {
    pub name: String,
    pub xbe_sha1: String,
    pub code_sections: Vec<String>,
    pub extra_entries: Vec<u32>,
    /// Speculative function seeds never accepted (known false positives,
    /// e.g. data constants that point inside instructions). Definite
    /// entries are not affected.
    pub exclude_functions: Vec<u32>,
    pub functions: BTreeMap<u32, FuncInfo>,
    /// Allowlisted check hits.
    pub allow: Vec<Allow>,
}

#[derive(Debug, thiserror::Error)]
pub enum ProfileError {
    #[error("cannot read profile {path}: {source}")]
    Io {
        path: PathBuf,
        source: std::io::Error,
    },
    #[error("invalid profile {path}: {msg}")]
    Parse { path: PathBuf, msg: String },
}

#[derive(Deserialize)]
struct RawFunc {
    name: String,
    #[serde(default)]
    flags_live_out: bool,
    #[serde(default)]
    hle: Option<String>,
    #[serde(default)]
    trace: bool,
    #[serde(default)]
    hook: Option<String>,
    #[serde(default)]
    hook_exit: Option<String>,
}

#[derive(Deserialize)]
struct Raw {
    name: String,
    xbe_sha1: String,
    #[serde(default)]
    code_sections: Vec<String>,
    #[serde(default)]
    extra_entries: Vec<u32>,
    #[serde(default)]
    exclude_functions: Vec<u32>,
    #[serde(default)]
    functions: BTreeMap<String, RawFunc>,
    #[serde(default)]
    allow: Vec<Allow>,
}

fn parse_addr(s: &str) -> Option<u32> {
    let h = s.strip_prefix("0x").or_else(|| s.strip_prefix("0X"))?;
    u32::from_str_radix(h, 16).ok()
}

impl Profile {
    pub fn parse(text: &str, path: &Path) -> Result<Profile, ProfileError> {
        let perr = |msg: String| ProfileError::Parse {
            path: path.to_path_buf(),
            msg,
        };
        let raw: Raw = toml::from_str(text).map_err(|e| perr(e.to_string()))?;
        let mut functions = BTreeMap::new();
        let mut hle_names = std::collections::BTreeSet::new();
        for (k, f) in raw.functions {
            let addr = parse_addr(&k).ok_or_else(|| perr(format!("bad function address '{k}'")))?;
            let ident = |h: &str| {
                h.chars().next().is_some_and(|c| c.is_ascii_alphabetic() || c == '_')
                    && h.chars().all(|c| c.is_ascii_alphanumeric() || c == '_')
            };
            if let Some(h) = &f.hook {
                if !ident(h) {
                    return Err(perr(format!("hook name '{h}' of {addr:#x} is not an identifier")));
                }
                if f.hle.is_some() {
                    return Err(perr(format!("{addr:#x} has both hle and hook")));
                }
            }
            if let Some(h) = &f.hook_exit {
                if !ident(h) {
                    return Err(perr(format!("hook_exit name '{h}' of {addr:#x} is not an identifier")));
                }
                if f.hle.is_some() {
                    return Err(perr(format!("{addr:#x} has both hle and hook_exit")));
                }
            }
            if let Some(h) = &f.hle {
                if !ident(h) {
                    return Err(perr(format!("hle name '{h}' of {addr:#x} is not an identifier")));
                }
                if !hle_names.insert(h.clone()) {
                    return Err(perr(format!("hle name '{h}' is used twice")));
                }
                if raw.exclude_functions.contains(&addr) {
                    return Err(perr(format!("{addr:#x} is both hle and excluded")));
                }
            }
            functions.insert(
                addr,
                FuncInfo {
                    name: f.name,
                    flags_live_out: f.flags_live_out,
                    hle: f.hle,
                    trace: f.trace,
                    hook: f.hook,
                    hook_exit: f.hook_exit,
                },
            );
        }
        for a in &raw.allow {
            if !crate::checks::CHECKS.contains(&a.check.as_str()) {
                return Err(perr(format!("[[allow]] names unknown check '{}'", a.check)));
            }
            if a.reason.trim().is_empty() {
                return Err(perr(format!(
                    "[[allow]] {} {:#x} has no reason",
                    a.check, a.addr
                )));
            }
        }
        Ok(Profile {
            name: raw.name,
            xbe_sha1: raw.xbe_sha1.to_lowercase(),
            code_sections: raw.code_sections,
            extra_entries: raw.extra_entries,
            exclude_functions: raw.exclude_functions,
            functions,
            allow: raw.allow,
        })
    }

    /// Loads `<dir>/<sha1>.toml`; `Ok(None)` when no such profile exists.
    pub fn load_for(sha1: &str, dir: &Path) -> Result<Option<Profile>, ProfileError> {
        let sha1 = sha1.to_lowercase();
        // Only plain hex names are valid; never let this escape `dir`.
        if sha1.is_empty() || !sha1.bytes().all(|b| b.is_ascii_hexdigit()) {
            return Ok(None);
        }
        let path = dir.join(format!("{sha1}.toml"));
        let text = match std::fs::read_to_string(&path) {
            Ok(t) => t,
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => return Ok(None),
            Err(source) => return Err(ProfileError::Io { path, source }),
        };
        let p = Profile::parse(&text, &path)?;
        if p.xbe_sha1 != sha1 {
            return Err(ProfileError::Parse {
                path,
                msg: format!("xbe_sha1 '{}' does not match file name", p.xbe_sha1),
            });
        }
        Ok(Some(p))
    }
}

pub fn profiles_dir() -> PathBuf {
    if let Some(d) = std::env::var_os("UC2_PROFILES") {
        return PathBuf::from(d);
    }
    if let Ok(exe) = std::env::current_exe()
        && let Some(d) = exe
            .parent()
            .and_then(|p| p.parent())
            .map(|p| p.join("share/uc2-native/profiles"))
        && d.is_dir()
    {
        return d;
    }
    Path::new(env!("CARGO_MANIFEST_DIR")).join("../../profiles")
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_functions_and_entries() {
        let t = r#"
name = "T"
xbe_sha1 = "ABCD"
code_sections = [".text"]
extra_entries = [0x401000]
exclude_functions = [0x402000, 0x403000]
[functions."0x00123456"]
name = "foo"
flags_live_out = true
"#;
        let p = Profile::parse(t, Path::new("x")).unwrap();
        assert_eq!(p.xbe_sha1, "abcd");
        assert_eq!(p.extra_entries, vec![0x401000]);
        assert_eq!(p.exclude_functions, vec![0x402000, 0x403000]);
        assert_eq!(
            p.functions[&0x123456],
            FuncInfo {
                name: "foo".into(),
                flags_live_out: true,
                hle: None,
                trace: false,
                hook: None,
                hook_exit: None,
            }
        );
    }

    #[test]
    fn parses_allow_entries() {
        let t = r#"
name = "T"
xbe_sha1 = "ab"
[[allow]]
check = "entry_flag_livein"
addr = 0x31627a
reason = "starts with pushfd"
"#;
        let p = Profile::parse(t, Path::new("x")).unwrap();
        assert_eq!(
            p.allow,
            vec![Allow {
                check: "entry_flag_livein".into(),
                addr: 0x31627a,
                reason: "starts with pushfd".into()
            }]
        );
        let unknown = t.replace("entry_flag_livein", "no_such_check");
        assert!(Profile::parse(&unknown, Path::new("x")).is_err());
        let no_reason = t.replace("starts with pushfd", " ");
        assert!(Profile::parse(&no_reason, Path::new("x")).is_err());
        let extra = format!("{t}typo = 1\n");
        assert!(Profile::parse(&extra, Path::new("x")).is_err());
    }

    #[test]
    fn bad_address_is_error() {
        let t = "name=\"T\"\nxbe_sha1=\"ab\"\n[functions.\"zz\"]\nname=\"f\"\n";
        assert!(Profile::parse(t, Path::new("x")).is_err());
    }

    #[test]
    fn missing_profile_is_none() {
        let d = std::env::temp_dir();
        assert!(Profile::load_for("0123abcd", &d).unwrap().is_none());
        assert!(Profile::load_for("../x", &d).unwrap().is_none());
    }

    #[test]
    fn hle_names_are_checked() {
        let base = "name = \"t\"\nxbe_sha1 = \"ab\"\n";
        let ok = format!("{base}[functions.\"0x1000\"]\nname = \"a\"\nhle = \"D3D_Clear\"\n");
        let p = Profile::parse(&ok, Path::new("x")).unwrap();
        assert_eq!(p.functions[&0x1000].hle.as_deref(), Some("D3D_Clear"));
        let bad = format!("{base}[functions.\"0x1000\"]\nname = \"a\"\nhle = \"9bad-name\"\n");
        assert!(Profile::parse(&bad, Path::new("x")).is_err());
        let dup = format!(
            "{base}[functions.\"0x1000\"]\nname = \"a\"\nhle = \"X\"\n[functions.\"0x2000\"]\nname = \"b\"\nhle = \"X\"\n"
        );
        assert!(Profile::parse(&dup, Path::new("x")).is_err());
        let excl = format!("{base}exclude_functions = [0x1000]\n[functions.\"0x1000\"]\nname = \"a\"\nhle = \"Y\"\n");
        assert!(Profile::parse(&excl, Path::new("x")).is_err());
    }
}
