//! Test-image builders (cargo feature `test-builders`; header `uc2fs_test.h`).


use std::ffi::{c_char, c_int, CStr};
use std::panic::{catch_unwind, AssertUnwindSafe};

const EIO: c_int = 5;
const EINVAL: c_int = 22;

#[repr(C)]
pub struct Uc2TestFile {
    pub path: *const c_char,
    pub data: *const u8,
    pub len: usize,
}

/// # Safety
/// `path` is a NUL-terminated string; `files` points at `n` valid entries
/// whose `path` is NUL-terminated and whose `data` is readable for `len`
/// bytes (`data` may be NULL only when `len` is 0).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn uc2fs_test_write_image(path: *const c_char, files: *const Uc2TestFile, n: usize) -> c_int {
    catch_unwind(AssertUnwindSafe(|| {
        if path.is_null() || (files.is_null() && n != 0) {
            return -EINVAL;
        }
        let Ok(out) = unsafe { CStr::from_ptr(path) }.to_str() else { return -EINVAL };
        let mut list: Vec<(&str, &[u8])> = Vec::with_capacity(n);
        for i in 0..n {
            let f = unsafe { &*files.add(i) };
            if f.path.is_null() || (f.data.is_null() && f.len != 0) {
                return -EINVAL;
            }
            let Ok(p) = unsafe { CStr::from_ptr(f.path) }.to_str() else { return -EINVAL };
            let d: &[u8] = if f.len == 0 { &[] } else { unsafe { std::slice::from_raw_parts(f.data, f.len) } };
            list.push((p, d));
        }
        match std::fs::write(out, xdvdfs::testimg::build_xiso(&list)) {
            Ok(()) => 0,
            Err(_) => -EIO,
        }
    }))
    .unwrap_or(-EIO)
}

#[repr(C)]
pub struct Uc2TestXbeSection {
    pub name: *const c_char,
    pub va: u32,
    pub data: *const u8,
    pub len: usize,
    /// Virtual size; 0 keeps the builder's default (`len` rounded up to a page).
    pub vsize: u32,
}

/// Builds a minimal retail XBE (base 0x10000) with the given sections and
/// parses it. Returns NULL on bad arguments or a parse failure.
///
/// # Safety
/// `secs` points at `n` valid entries whose `name` is NUL-terminated and whose
/// `data` is readable for `len` bytes (`data` may be NULL only when `len` is 0).
#[unsafe(no_mangle)]
pub unsafe extern "C" fn uc2xbe_test_build(secs: *const Uc2TestXbeSection, n: usize, entry: u32) -> *mut crate::Uc2Xbe {
    catch_unwind(AssertUnwindSafe(|| {
        if secs.is_null() && n != 0 {
            return std::ptr::null_mut();
        }
        let mut list: Vec<(&str, u32, &[u8], u32)> = Vec::with_capacity(n);
        let mut vsizes = Vec::with_capacity(n);
        for i in 0..n {
            let s = unsafe { &*secs.add(i) };
            if s.name.is_null() || (s.data.is_null() && s.len != 0) {
                return std::ptr::null_mut();
            }
            let Ok(name) = unsafe { CStr::from_ptr(s.name) }.to_str() else { return std::ptr::null_mut() };
            let d: &[u8] = if s.len == 0 { &[] } else { unsafe { std::slice::from_raw_parts(s.data, s.len) } };
            list.push((name, s.va, d, 7));
            vsizes.push(s.vsize);
        }
        let mut bytes = xbe::testxbe::build_xbe(&list, entry);
        // Section headers start at 0x400, 56 bytes each; virtual size is at +8.
        for (i, &vs) in vsizes.iter().enumerate() {
            if vs != 0 {
                let off = 0x400 + i * 56 + 8;
                bytes[off..off + 4].copy_from_slice(&vs.to_le_bytes());
            }
        }
        match xbe::Xbe::parse(bytes) {
            Ok(x) => Box::into_raw(Box::new(crate::Uc2Xbe { xbe: x })),
            Err(_) => std::ptr::null_mut(),
        }
    }))
    .unwrap_or(std::ptr::null_mut())
}
