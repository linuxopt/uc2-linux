//! Test-image builders (cargo feature `test-builders`; header `uc2fs_test.h`).
//! Task 2 adds `uc2xbe_test_build` here.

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
