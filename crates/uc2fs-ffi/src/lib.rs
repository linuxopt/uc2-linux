//! C ABI over `xdvdfs` and `xbe` (see `runtime/include/uc2rt/uc2fs.h`).
//!
//! Every exported function checks its pointer arguments for NULL and catches
//! panics at the boundary, turning them into error returns.

use std::ffi::{c_char, c_int, c_void, CStr, CString};
use std::panic::{catch_unwind, AssertUnwindSafe};
use std::path::Path;
use xdvdfs::{FsError, GameFs};

#[cfg(feature = "test-builders")]
mod test_builders;

#[cfg(test)]
use errno as libc_errno;

/// errno values (Linux), negated by callers.
mod errno {
    pub const ENOENT: i32 = 2;
    pub const EIO: i32 = 5;
    pub const ENOTDIR: i32 = 20;
    pub const EISDIR: i32 = 21;
    pub const EINVAL: i32 = 22;
}

const ATTR_DIRECTORY: u32 = 0x10;
const ATTR_NORMAL: u32 = 0x80;

pub struct Uc2Disc {
    fs: Box<dyn GameFs>,
}

pub struct Uc2Xbe {
    xbe: xbe::Xbe,
}

#[repr(C)]
#[derive(Debug, Default, Clone, Copy)]
pub struct Uc2FsStat {
    pub size: u64,
    pub attrs: u32,
    pub is_dir: u8,
}

#[repr(C)]
#[derive(Debug, Default, Clone, Copy)]
pub struct Uc2XbeInfo {
    pub base: u32,
    pub entry: u32,
    pub kernel_thunk: u32,
    pub tls: u32,
    pub stack_commit: u32,
    pub image_size: u32,
    pub title_id: u32,
    pub n_sections: u32,
    pub n_imports: u32,
}

#[repr(C)]
#[derive(Debug, Clone, Copy)]
pub struct Uc2XbeSection {
    pub name: [c_char; 16],
    pub va: u32,
    pub vsize: u32,
    pub raw: *const u8,
    pub raw_size: u32,
}

impl Default for Uc2XbeSection {
    fn default() -> Self {
        Self { name: [0; 16], va: 0, vsize: 0, raw: std::ptr::null(), raw_size: 0 }
    }
}

#[repr(C)]
#[derive(Debug, Default, Clone, Copy)]
pub struct Uc2XbeTls {
    pub raw_start: u32,
    pub raw_end: u32,
    pub index_addr: u32,
    pub callbacks: u32,
    pub zero_fill: u32,
}

type ListCb = extern "C" fn(*mut c_void, *const c_char, *const Uc2FsStat) -> c_int;

/// Run `f`, mapping a panic to `on_panic`.
fn guard<T>(on_panic: T, f: impl FnOnce() -> T) -> T {
    catch_unwind(AssertUnwindSafe(f)).unwrap_or(on_panic)
}

/// Copy `msg` into the caller's buffer, truncated, always NUL-terminated.
unsafe fn set_err(err: *mut c_char, errlen: usize, msg: &str) {
    if err.is_null() || errlen == 0 {
        return;
    }
    let n = msg.len().min(errlen - 1);
    unsafe {
        std::ptr::copy_nonoverlapping(msg.as_ptr(), err.cast::<u8>(), n);
        *err.add(n) = 0;
    }
}

fn errno_of(e: &FsError) -> i32 {
    match e {
        FsError::NotFound(_) => errno::ENOENT,
        _ => errno::EIO,
    }
}

fn to_stat(e: &xdvdfs::DirEntry) -> Uc2FsStat {
    Uc2FsStat {
        size: if e.is_dir { 0 } else { e.size },
        attrs: if e.is_dir { ATTR_DIRECTORY } else { ATTR_NORMAL },
        is_dir: e.is_dir as u8,
    }
}

unsafe fn cstr<'a>(p: *const c_char) -> Option<&'a str> {
    if p.is_null() {
        return None;
    }
    unsafe { CStr::from_ptr(p) }.to_str().ok()
}

/// Resolve `path` component by component (case-insensitively), telling a
/// missing component (ENOENT) from a file used as a directory (ENOTDIR).
fn resolve(fs: &dyn GameFs, path: &str) -> Result<Uc2FsStat, i32> {
    let root = Uc2FsStat { size: 0, attrs: ATTR_DIRECTORY, is_dir: 1 };
    let comps: Vec<&str> = path.split(['/', '\\']).filter(|c| !c.is_empty()).collect();
    let mut cur = root;
    let mut prefix = String::new();
    for (i, comp) in comps.iter().enumerate() {
        if cur.is_dir == 0 {
            return Err(errno::ENOTDIR);
        }
        let entries = fs.list(&prefix).map_err(|e| errno_of(&e))?;
        let e = entries
            .iter()
            .find(|e| e.name.eq_ignore_ascii_case(comp))
            .ok_or(errno::ENOENT)?;
        cur = to_stat(e);
        if i + 1 < comps.len() && cur.is_dir == 0 {
            return Err(errno::ENOTDIR);
        }
        prefix.push('/');
        prefix.push_str(&e.name);
    }
    Ok(cur)
}

/// # Safety
/// `path` is a NUL-terminated string; `err` (if non-NULL) has `errlen` bytes.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn uc2fs_open(path: *const c_char, err: *mut c_char, errlen: usize) -> *mut Uc2Disc {
    guard(std::ptr::null_mut(), || {
        let Some(p) = (unsafe { cstr(path) }) else {
            unsafe { set_err(err, errlen, "invalid path argument") };
            return std::ptr::null_mut();
        };
        match xdvdfs::open(Path::new(p)) {
            Ok(fs) => Box::into_raw(Box::new(Uc2Disc { fs })),
            Err(e) => {
                unsafe { set_err(err, errlen, &format!("{p}: {e}")) };
                std::ptr::null_mut()
            }
        }
    })
}

/// # Safety
/// `d` is NULL or a pointer from `uc2fs_open`, not used afterwards.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn uc2fs_close(d: *mut Uc2Disc) {
    if !d.is_null() {
        let _ = catch_unwind(AssertUnwindSafe(|| drop(unsafe { Box::from_raw(d) })));
    }
}

/// # Safety
/// Pointers are NULL or valid; `path` is NUL-terminated.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn uc2fs_stat(d: *mut Uc2Disc, path: *const c_char, out: *mut Uc2FsStat) -> c_int {
    guard(-errno::EIO, || {
        let (Some(d), Some(p)) = (unsafe { d.as_ref() }, unsafe { cstr(path) }) else {
            return -errno::EINVAL;
        };
        if out.is_null() {
            return -errno::EINVAL;
        }
        match resolve(d.fs.as_ref(), p) {
            Ok(s) => {
                unsafe { *out = s };
                0
            }
            Err(e) => -e,
        }
    })
}

/// # Safety
/// `buf` is writable for `len` bytes; other pointers as for `uc2fs_stat`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn uc2fs_read(
    d: *mut Uc2Disc,
    path: *const c_char,
    off: u64,
    buf: *mut c_void,
    len: u64,
) -> i64 {
    guard(-(errno::EIO as i64), || {
        let (Some(d), Some(p)) = (unsafe { d.as_ref() }, unsafe { cstr(path) }) else {
            return -(errno::EINVAL as i64);
        };
        if buf.is_null() && len != 0 {
            return -(errno::EINVAL as i64);
        }
        match resolve(d.fs.as_ref(), p) {
            Err(e) => return -(e as i64),
            Ok(s) if s.is_dir != 0 => return -(errno::EISDIR as i64),
            Ok(_) => {}
        }
        let len = len.min(i64::MAX as u64) as usize;
        let out: &mut [u8] =
            if len == 0 { &mut [] } else { unsafe { std::slice::from_raw_parts_mut(buf.cast::<u8>(), len) } };
        let mut done = 0usize;
        while done < out.len() {
            let Some(at) = off.checked_add(done as u64) else { return -(errno::EINVAL as i64) };
            match d.fs.read_at(p, at, &mut out[done..]) {
                Ok(0) => break,
                Ok(n) => done += n,
                Err(e) => return -(errno_of(&e) as i64),
            }
        }
        done as i64
    })
}

/// # Safety
/// `cb` must be a valid callback; `user` is passed through untouched.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn uc2fs_list(d: *mut Uc2Disc, dir: *const c_char, cb: Option<ListCb>, user: *mut c_void) -> c_int {
    guard(-errno::EIO, || {
        let (Some(d), Some(p), Some(cb)) = (unsafe { d.as_ref() }, unsafe { cstr(dir) }, cb) else {
            return -errno::EINVAL;
        };
        match resolve(d.fs.as_ref(), p) {
            Err(e) => return -e,
            Ok(s) if s.is_dir == 0 => return -errno::ENOTDIR,
            Ok(_) => {}
        }
        let entries = match d.fs.list(p) {
            Ok(e) => e,
            Err(e) => return -errno_of(&e),
        };
        for e in &entries {
            let Ok(name) = CString::new(e.name.as_str()) else { return -errno::EIO };
            let st = to_stat(e);
            let r = cb(user, name.as_ptr(), &st);
            if r != 0 {
                return r;
            }
        }
        0
    })
}

/// # Safety
/// As `uc2fs_open`.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn uc2xbe_load(d: *mut Uc2Disc, err: *mut c_char, errlen: usize) -> *mut Uc2Xbe {
    guard(std::ptr::null_mut(), || {
        let Some(d) = (unsafe { d.as_ref() }) else {
            unsafe { set_err(err, errlen, "no disc") };
            return std::ptr::null_mut();
        };
        let bytes = match d.fs.read("default.xbe") {
            Ok(b) => b,
            Err(e) => {
                unsafe { set_err(err, errlen, &format!("default.xbe: {e}")) };
                return std::ptr::null_mut();
            }
        };
        match xbe::Xbe::parse(bytes) {
            Ok(x) => Box::into_raw(Box::new(Uc2Xbe { xbe: x })),
            Err(e) => {
                unsafe { set_err(err, errlen, &format!("default.xbe: {e}")) };
                std::ptr::null_mut()
            }
        }
    })
}

/// # Safety
/// `x` is NULL or a pointer from `uc2xbe_load`, not used afterwards.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn uc2xbe_free(x: *mut Uc2Xbe) {
    if !x.is_null() {
        let _ = catch_unwind(AssertUnwindSafe(|| drop(unsafe { Box::from_raw(x) })));
    }
}

/// # Safety
/// Pointers are NULL or valid. `out` is zeroed when `x` is NULL.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn uc2xbe_info(x: *const Uc2Xbe, out: *mut Uc2XbeInfo) {
    if out.is_null() {
        return;
    }
    let _ = catch_unwind(AssertUnwindSafe(|| {
        let info = match unsafe { x.as_ref() } {
            None => Uc2XbeInfo::default(),
            Some(x) => {
                let x = &x.xbe;
                Uc2XbeInfo {
                    base: x.base,
                    entry: x.entry,
                    kernel_thunk: x.kernel_thunk,
                    tls: x.tls,
                    stack_commit: x.stack_commit,
                    image_size: x.image().len() as u32,
                    title_id: x.cert.title_id,
                    n_sections: x.sections.len() as u32,
                    n_imports: x.kernel_imports.len() as u32,
                }
            }
        };
        unsafe { *out = info };
    }));
}

/// # Safety
/// Pointers are NULL or valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn uc2xbe_section(x: *const Uc2Xbe, i: u32, out: *mut Uc2XbeSection) -> c_int {
    guard(-errno::EIO, || {
        let Some(x) = (unsafe { x.as_ref() }) else { return -errno::EINVAL };
        if out.is_null() {
            return -errno::EINVAL;
        }
        let Some(s) = x.xbe.sections.get(i as usize) else { return -errno::EINVAL };
        let raw_size = s.raw_size.min(s.vsize);
        let raw = if raw_size == 0 {
            std::ptr::null()
        } else {
            match x.xbe.read_va(s.va, raw_size as usize) {
                Some(b) => b.as_ptr(),
                None => return -errno::EIO,
            }
        };
        let mut o = Uc2XbeSection { name: [0; 16], va: s.va, vsize: s.vsize, raw, raw_size };
        for (dst, src) in o.name.iter_mut().take(15).zip(s.name.bytes()) {
            *dst = src as c_char;
        }
        unsafe { *out = o };
        0
    })
}

/// # Safety
/// `len` is NULL or writable.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn uc2xbe_image(x: *const Uc2Xbe, len: *mut u32) -> *const u8 {
    guard(std::ptr::null(), || {
        let Some(x) = (unsafe { x.as_ref() }) else {
            if !len.is_null() {
                unsafe { *len = 0 };
            }
            return std::ptr::null();
        };
        let img = x.xbe.image();
        if !len.is_null() {
            unsafe { *len = img.len() as u32 };
        }
        img.as_ptr()
    })
}

/// # Safety
/// `x` is NULL or valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn uc2xbe_import(x: *const Uc2Xbe, i: u32) -> u32 {
    guard(0, || {
        unsafe { x.as_ref() }.and_then(|x| x.xbe.kernel_imports.get(i as usize).copied()).unwrap_or(0)
    })
}

/// # Safety
/// Pointers are NULL or valid.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn uc2xbe_tls(x: *const Uc2Xbe, out: *mut Uc2XbeTls) -> c_int {
    guard(-errno::EIO, || {
        let Some(x) = (unsafe { x.as_ref() }) else { return -errno::EINVAL };
        if out.is_null() {
            return -errno::EINVAL;
        }
        match x.xbe.tls_directory() {
            None => -errno::ENOENT,
            Some(t) => {
                unsafe {
                    *out = Uc2XbeTls {
                        raw_start: t.raw_start,
                        raw_end: t.raw_end,
                        index_addr: t.index_addr,
                        callbacks: t.callbacks,
                        zero_fill: t.zero_fill,
                    }
                };
                0
            }
        }
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    #[cfg(feature = "test-builders")]
    use crate::test_builders::*;
    use std::ffi::{c_char, c_void, CStr, CString};
    use std::ptr::{null, null_mut};

    fn image(files: &[(&str, &[u8])]) -> (tempfile::TempDir, CString) {
        let d = tempfile::tempdir().unwrap();
        let p = d.path().join("a b,(c).iso");
        std::fs::write(&p, xdvdfs::testimg::build_xiso(files)).unwrap();
        let c = CString::new(p.to_str().unwrap()).unwrap();
        (d, c)
    }

    fn open(path: &CString) -> *mut Uc2Disc {
        let mut err = [0 as c_char; 256];
        let d = unsafe { uc2fs_open(path.as_ptr(), err.as_mut_ptr(), err.len()) };
        assert!(!d.is_null(), "{}", unsafe { CStr::from_ptr(err.as_ptr()) }.to_string_lossy());
        d
    }

    fn sample() -> (tempfile::TempDir, CString) {
        image(&[("default.xbe", b"XBEH1234"), ("System/Default.ini", b"[x]\n"), ("Media/a.bin", &[7u8; 5000])])
    }

    fn c(s: &str) -> CString {
        CString::new(s).unwrap()
    }

    #[test]
    fn stat_read_and_case_insensitive_lookup() {
        let (_d, p) = sample();
        let disc = open(&p);
        let mut st = Uc2FsStat { size: 99, attrs: 0, is_dir: 9 };
        assert_eq!(unsafe { uc2fs_stat(disc, c("DEFAULT.XBE").as_ptr(), &mut st) }, 0);
        assert_eq!((st.size, st.is_dir, st.attrs), (8, 0, 0x80));
        assert_eq!(unsafe { uc2fs_stat(disc, c("\\system\\DEFAULT.ini").as_ptr(), &mut st) }, 0);
        assert_eq!(st.size, 4);
        assert_eq!(unsafe { uc2fs_stat(disc, c("/SYSTEM").as_ptr(), &mut st) }, 0);
        assert_eq!((st.is_dir, st.attrs), (1, 0x10));
        assert_eq!(unsafe { uc2fs_stat(disc, c("").as_ptr(), &mut st) }, 0);
        assert_eq!(st.is_dir, 1);

        let mut buf = [0u8; 16];
        let n = unsafe { uc2fs_read(disc, c("default.xbe").as_ptr(), 4, buf.as_mut_ptr().cast(), 16) };
        assert_eq!(n, 4);
        assert_eq!(&buf[..4], b"1234");
        assert_eq!(unsafe { uc2fs_read(disc, c("default.xbe").as_ptr(), 8, buf.as_mut_ptr().cast(), 16) }, 0);
        // A far offset reads nothing (and offsets are added with checked_add).
        assert_eq!(
            unsafe { uc2fs_read(disc, c("media/a.bin").as_ptr(), u64::MAX, buf.as_mut_ptr().cast(), 16) },
            0
        );
        // Spans a sector boundary.
        let mut big = vec![0u8; 3000];
        let n = unsafe { uc2fs_read(disc, c("media/A.BIN").as_ptr(), 2000, big.as_mut_ptr().cast(), 3000) };
        assert_eq!(n, 3000);
        assert!(big.iter().all(|&b| b == 7));
        unsafe { uc2fs_close(disc) };
    }

    #[test]
    fn errors_are_negative_errno() {
        let (_d, p) = sample();
        let disc = open(&p);
        let mut st = Uc2FsStat { size: 0, attrs: 0, is_dir: 0 };
        let mut buf = [0u8; 4];
        assert_eq!(unsafe { uc2fs_stat(disc, c("nope").as_ptr(), &mut st) }, -libc_errno::ENOENT);
        assert_eq!(unsafe { uc2fs_stat(disc, c("system/nope/x").as_ptr(), &mut st) }, -libc_errno::ENOENT);
        assert_eq!(unsafe { uc2fs_stat(disc, c("default.xbe/x").as_ptr(), &mut st) }, -libc_errno::ENOTDIR);
        assert_eq!(
            unsafe { uc2fs_read(disc, c("nope").as_ptr(), 0, buf.as_mut_ptr().cast(), 4) },
            -(libc_errno::ENOENT as i64)
        );
        assert_eq!(
            unsafe { uc2fs_read(disc, c("system").as_ptr(), 0, buf.as_mut_ptr().cast(), 4) },
            -(libc_errno::EISDIR as i64)
        );
        // NULL arguments are rejected, not dereferenced.
        assert_eq!(unsafe { uc2fs_stat(null_mut(), c("a").as_ptr(), &mut st) }, -libc_errno::EINVAL);
        assert_eq!(unsafe { uc2fs_stat(disc, null(), &mut st) }, -libc_errno::EINVAL);
        assert_eq!(unsafe { uc2fs_stat(disc, c("a").as_ptr(), null_mut()) }, -libc_errno::EINVAL);
        assert_eq!(
            unsafe { uc2fs_read(disc, c("default.xbe").as_ptr(), 0, null_mut(), 4) },
            -(libc_errno::EINVAL as i64)
        );
        unsafe { uc2fs_close(disc) };
        unsafe { uc2fs_close(null_mut()) };
    }

    extern "C" fn collect(user: *mut c_void, name: *const c_char, st: *const Uc2FsStat) -> i32 {
        let v = unsafe { &mut *(user as *mut Vec<(String, u64, u8)>) };
        let st = unsafe { &*st };
        v.push((unsafe { CStr::from_ptr(name) }.to_string_lossy().into_owned(), st.size, st.is_dir));
        0
    }
    extern "C" fn stop_after_one(user: *mut c_void, _: *const c_char, _: *const Uc2FsStat) -> i32 {
        let n = unsafe { &mut *(user as *mut u32) };
        *n += 1;
        42
    }

    #[test]
    fn list_directories() {
        let (_d, p) = sample();
        let disc = open(&p);
        let mut v: Vec<(String, u64, u8)> = Vec::new();
        assert_eq!(unsafe { uc2fs_list(disc, c("").as_ptr(), Some(collect), (&mut v as *mut Vec<_>).cast()) }, 0);
        v.sort();
        assert_eq!(
            v,
            vec![("Media".to_string(), 0, 1), ("System".to_string(), 0, 1), ("default.xbe".to_string(), 8, 0)]
        );
        v.clear();
        assert_eq!(unsafe { uc2fs_list(disc, c("SYSTEM/").as_ptr(), Some(collect), (&mut v as *mut Vec<_>).cast()) }, 0);
        assert_eq!(v, vec![("Default.ini".to_string(), 4, 0)]);
        let mut n = 0u32;
        assert_eq!(unsafe { uc2fs_list(disc, c("").as_ptr(), Some(stop_after_one), (&mut n as *mut u32).cast()) }, 42);
        assert_eq!(n, 1);
        assert_eq!(unsafe { uc2fs_list(disc, c("nope").as_ptr(), Some(collect), null_mut()) }, -libc_errno::ENOENT);
        assert_eq!(unsafe { uc2fs_list(disc, c("default.xbe").as_ptr(), Some(collect), null_mut()) }, -libc_errno::ENOTDIR);
        unsafe { uc2fs_close(disc) };
    }

    #[test]
    fn open_failures_set_err() {
        let d = tempfile::tempdir().unwrap();
        let junk = d.path().join("junk");
        std::fs::write(&junk, vec![0x55u8; 100_000]).unwrap();
        let mut err = [0 as c_char; 128];
        let p = CString::new(junk.to_str().unwrap()).unwrap();
        assert!(unsafe { uc2fs_open(p.as_ptr(), err.as_mut_ptr(), err.len()) }.is_null());
        assert!(!unsafe { CStr::from_ptr(err.as_ptr()) }.to_bytes().is_empty());
        // Missing file; tiny error buffer is truncated and NUL-terminated.
        let mut small = [0x7f as c_char; 4];
        let m = c("/definitely/not/here.iso");
        assert!(unsafe { uc2fs_open(m.as_ptr(), small.as_mut_ptr(), small.len()) }.is_null());
        assert_eq!(unsafe { CStr::from_ptr(small.as_ptr()) }.to_bytes().len(), 3);
        // NULL path and NULL/zero-length err buffers must not crash.
        assert!(unsafe { uc2fs_open(null(), err.as_mut_ptr(), err.len()) }.is_null());
        assert!(unsafe { uc2fs_open(m.as_ptr(), null_mut(), 0) }.is_null());
    }

    #[test]
    fn xbe_load_info_sections_and_tls() {
        use xbe::testxbe::build_xbe_with_imports;
        let mut b = build_xbe_with_imports(
            &[(".text", 0x11000, &[0x90, 0x91, 0x92, 0x93][..], 0x6), (".data", 0x20000, &[1, 2, 3][..], 3)],
            0x11000,
            &[1, 2, 3],
            xbe::XbeKind::Retail,
        );
        b[0x130..0x134].copy_from_slice(&0x10000u32.to_le_bytes());
        b[0x12C..0x130].copy_from_slice(&(0x10000u32 + 0x300).to_le_bytes());
        for (i, v) in [0x20000u32, 0x20003, 0x20100, 0x20200, 0x40].into_iter().enumerate() {
            b[0x300 + i * 4..0x304 + i * 4].copy_from_slice(&v.to_le_bytes());
        }
        let (_d, p) = image(&[("default.xbe", &b)]);
        let disc = open(&p);
        let mut err = [0 as c_char; 128];
        let x = unsafe { uc2xbe_load(disc, err.as_mut_ptr(), err.len()) };
        assert!(!x.is_null());
        let mut info = Uc2XbeInfo::default();
        unsafe { uc2xbe_info(x, &mut info) };
        assert_eq!(
            (info.base, info.entry, info.tls, info.stack_commit, info.title_id, info.n_sections, info.n_imports),
            (0x10000, 0x11000, 0x10300, 0x10000, 0x4D570021, 2, 3)
        );
        let mut len = 0u32;
        let img = unsafe { uc2xbe_image(x, &mut len) };
        assert_eq!(len, info.image_size);
        assert_eq!(unsafe { std::slice::from_raw_parts(img, 4) }, b"XBEH");
        let mut s = Uc2XbeSection::default();
        assert_eq!(unsafe { uc2xbe_section(x, 1, &mut s) }, 0);
        assert_eq!(unsafe { CStr::from_ptr(s.name.as_ptr()) }.to_str().unwrap(), ".data");
        assert_eq!((s.va, s.raw_size), (0x20000, 3));
        assert_eq!(unsafe { std::slice::from_raw_parts(s.raw, 3) }, &[1, 2, 3]);
        assert_eq!(unsafe { uc2xbe_section(x, 2, &mut s) }, -libc_errno::EINVAL);
        assert_eq!(unsafe { uc2xbe_import(x, 2) }, 3);
        assert_eq!(unsafe { uc2xbe_import(x, 3) }, 0);
        let mut t = Uc2XbeTls::default();
        assert_eq!(unsafe { uc2xbe_tls(x, &mut t) }, 0);
        assert_eq!((t.raw_start, t.raw_end, t.index_addr, t.callbacks, t.zero_fill), (0x20000, 0x20003, 0x20100, 0x20200, 0x40));
        unsafe { uc2xbe_free(x) };
        unsafe { uc2xbe_free(null_mut()) };

        // A disc whose default.xbe is junk fails with a message.
        let (_d2, p2) = image(&[("default.xbe", b"not an xbe at all")]);
        let disc2 = open(&p2);
        assert!(unsafe { uc2xbe_load(disc2, err.as_mut_ptr(), err.len()) }.is_null());
        assert!(!unsafe { CStr::from_ptr(err.as_ptr()) }.to_bytes().is_empty());
        unsafe { uc2fs_close(disc2) };
        unsafe { uc2fs_close(disc) };
    }

    #[cfg(feature = "test-builders")]
    #[test]
    fn test_builder_writes_a_readable_image() {
        let d = tempfile::tempdir().unwrap();
        let p = CString::new(d.path().join("x y,(z).iso").to_str().unwrap()).unwrap();
        let (a, b) = (c("Sys/A.txt"), c("b.bin"));
        let files = [
            Uc2TestFile { path: a.as_ptr(), data: b"hello".as_ptr(), len: 5 },
            Uc2TestFile { path: b.as_ptr(), data: null(), len: 0 },
        ];
        assert_eq!(unsafe { uc2fs_test_write_image(p.as_ptr(), files.as_ptr(), files.len()) }, 0);
        let disc = open(&p);
        let mut buf = [0u8; 8];
        assert_eq!(unsafe { uc2fs_read(disc, c("sys/a.TXT").as_ptr(), 0, buf.as_mut_ptr().cast(), 8) }, 5);
        assert_eq!(&buf[..5], b"hello");
        unsafe { uc2fs_close(disc) };
        assert_eq!(unsafe { uc2fs_test_write_image(null(), files.as_ptr(), 2) }, -libc_errno::EINVAL);
    }
}
